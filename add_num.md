# Plan: Add `num` dtype (int+float) consistently

## Goal
Add a new numeric dtype `num` that can hold both integer and floating-point numeric values, and make numeric behavior consistent across Lightning syntax.

Requested behavior:
- `num` can hold ints and floats.
- Add `tonum()` and `num()` conversion functions.
- `let x = 5` / `let x = 2.5` should default to `num`.
- `5/2` should produce `2.5` (numeric/decimal division), not integer-truncated output.
- Consistent through all language syntax (literals, variables, consts, params, returns, arrays/objects fields where applicable, arithmetic/comparisons, conversions, typeof, formatting/printing, C interop paths).

## Current state (relevant)
- Types are `TYPE_INT, TYPE_FLOAT, TYPE_STRING, TYPE_CHAR, TYPE_BOOL, TYPE_OBJECT, TYPE_NULL, TYPE_ARRAY, TYPE_VOID` (`source_code/compiler/source/src/ltng.h`).
- Values are runtime string-backed (`char*` / `_ltng_ds_*`) in generated C; numeric ops often emit C numeric expressions and then stringify when needed.
- Numeric literal inference and operator typing are handled mainly in `source_code/compiler/source/src/parser_expr.c`.
- Type keywords/conversion recognition is in `source_code/compiler/source/src/parser_sym.c` and parser/codegen switch sites.
- Existing tests assert current int/float behavior (including `typeof` and integer division cases), so this is a semantics change that requires test updates/additions.

## Semantics (target, clarified)
### `num` type
- `num` is the general numeric type (accepts integer and float numeric values).
- Int/float literal values themselves do **not** become `num`:
  - `typeof(5)` => `int`
  - `typeof(3.14)` => `float`
- A mutable, unlocked `let` variable declared with an int or float value becomes `num`:
  - `let x = 5` => `x` is `num`
  - `let x = 3.14` => `x` is `num`
- Explicit `num` declaration is supported:
  - `let x = num` => `x` is `num` (mutable/unlocked num slot)
- `const` is immutable, so it keeps its concrete literal/value type (does not become `num`).
- `int` and `float` remain explicit/conversion/compatibility types.
- `num` variables can hold both int and float values after declaration (the key property).

### Propagation behavior
- `typeof()` of a call to an untyped dynamic function is specialized at the call
  site when the shape is statically recognizable:
  - Dynamic param-add: a function whose body is a single return of a
    `_ltng_add_sn` tree over bare parameters (e.g. `a+b`, `(a+b)`, `a+b+c`) is
    treated as `num` when all referenced actual arguments are numeric
    (`typeof(add(1, 2))` => `num`), otherwise string concatenation
    (`typeof(add("a", "b"))` => `string`).
  - Array-index add: `function firstsum(a) { return a[1] + a[2] }` (same-param
    array-index `_ltng_add_sn` shape) is `num` when the actual array argument has
    a numeric element type, otherwise `string`.
  Calls whose argument types are not statically known still fall back to `string`.
- Array element type information is propagated through function parameters (for the
  index-add return shape above) and through function return values: a function that
  returns an array literal keeps its element type, so `let r = mk()` (where `mk`
  returns `[n, m]`) preserves `typeof(r[1])` => `num`. This also applies to
  `.copy()`/`.slice()` chains and to `set` of an array variable from such a call.
- Remaining conservative cases (no speculative generalization): returning an array
  parameter unchanged, array element expressions outside the recognized shapes
  (e.g. `a[1]*a[2]` / `a[1]+5` / `return a[1]` when element type is unknown, or
  constructing a new array literal from unknown elements) may still be inferred as
  unknown/string-typed. Unknown element types remain `TYPE_NULL` and read as
  unknown, preserving legacy string behavior.

### Division/modulo
- `/` on numeric operands defaults to numeric (non-truncating) result for `num` (e.g. `5/2 == 2.5`).
- `%` for `num` should follow a defined numeric rule (recommend float-safe modulo via existing `_LTNG_*MOD_D` path when num is float-capable; document exact behavior).
- Explicit integer division behavior must be decided:
  - Option A (recommended): keep `toint(...)`/`int(...)` for integer-specific results; `num` division is decimal.
  - Option B: add explicit integer division operator/helper (only if needed).
- Division/modulo by zero diagnostics remain.

### Conversions
- Add `num(x)` and `tonum(x)` builtins (same syntax family as `int/toint/float/tofloat/...`).
- `tonum` accepts numeric strings/ints/floats/bools/chars per existing conversion rules (define exact table).
- Invalid numeric conversion should produce the same style of diagnostics/runtime behavior as existing `toint/tofloat`.
- `typeof(num(x))` is `num`.

### Assignment/compatibility
- `num` can accept int and float values.
- `int`/`float`/`num` interoperability rules must be explicit and consistent:
  - assigning `int` literal/value to `num`: OK
  - assigning `float` literal/value to `num`: OK
  - assigning `num` to `int`/`float`: follow conversion/immutability rules (likely require explicit conversion where type-locked; document)
- Preserve existing `set`/type-lock behavior unless intentionally changed; update errors/tests accordingly.

## Code touchpoints (by file)

### 1) Type system / headers
- `source_code/compiler/source/src/ltng.h`
  - Add `TYPE_NUM` to `VarType` enum.
  - Update any type-related prototypes/comments if needed.

### 2) Symbol/type helpers
- `source_code/compiler/source/src/parser_sym.c`
  - `type_keyword_to_vartype`: recognize `num`.
  - `is_type_keyword`: include `num`.
  - `is_type_conversion`: include `tonum` and `num`.
  - Any reserved/type-name tables that currently list only int/float/string/char/bool/obj/array/null.

### 3) Expression parsing / typing / folding
- `source_code/compiler/source/src/parser_expr.c` (main work)
  - Add `num` handling to type name helpers (`var_type_name` / typeof helpers).
  - Recognize `tonum`/`num` in all conversion detection paths (not just one block):
    - constant-fold conversion path
    - identifier-call conversion path
    - conversion-kind checks (`_ck_int/_ck_float/_ck_str/_ck_bool/_ck_char`) or introduce `_ck_num` cleanly
    - any `strcmp(..., "tofloat")`/`"float"` conversion-name switches/lists
  - Literal inference:
    - `TOKEN_INT_LIT` => `TYPE_NUM` by default
    - `TOKEN_FLOAT_LIT` => `TYPE_NUM` by default
  - Numeric type promotion:
    - `INT/FLOAT/NUM` combinations should yield `NUM` (unless a context requires bool/string/explicit cast)
    - unary `+/-` on NUM stays NUM
    - increment/decrement on NUM works (preserve numeric semantics; define string formatting)
  - Division/modulo:
    - treat `TYPE_NUM` as floating-capable division/modulo path (`_LTNG_NZDIV_D`/`_LTNG_NZMOD_D` or equivalent)
    - ensure `5/2` emits decimal result
  - Stringification rule (critical): when expression result is numeric (NUM/FLOAT/INT) but consumer expects string (e.g. write arg, string concat context, general expression embedding), emit a C string expression (not raw `double`).
    - Audit all places that currently emit raw numeric C for arithmetic in string contexts.
    - Use a consistent formatter (e.g. `%g`/existing numeric formatting helper) for NUM.
  - `typeof` folding/formatting must return `num` for NUM.

### 4) Statement parsing / declarations / conversions
- `source_code/compiler/source/src/parser_stmt.c`
  - `type_name_str` / type printing: include `TYPE_NUM`.
  - All conversion-keyword checks currently listing `tofloat/float` also handle `tonum/num` as appropriate.
  - `let/const` inference:
    - default numeric inference should result in `TYPE_NUM` for int/float literals and numeric expressions.
  - Type immutability/assignment checks:
    - allow NUM where int/float numeric compatibility is intended.
    - define/implement explicit rules for NUM <-> INT/FLOAT <-> BOOL/STRING/CHAR.
  - Function param/return parsing if it accepts type keywords (add `num`).
  - For-loop / index / conversion contexts that special-case INT/FLOAT must include NUM.

### 5) Codegen
- `source_code/compiler/source/src/codegen.c`
  - `default_for(TYPE_NUM)`.
  - Any switch over `VarType` that is missing `TYPE_NUM`.
  - Numeric formatting/printing paths:
    - ensure NUM values print as decimal (`2.5`) and integers sensibly (`5` or `5.0`? choose one; recommend `%g`-style normalization for NUM).
  - Conversion codegen paths (`toint/tofloat/...`) add `tonum/num` behavior.
  - Arithmetic codegen paths must not emit raw double into `char*` slots.
  - Array/object typed fields and metadata must accept/store NUM.

### 6) Lexer (only if needed)
- `source_code/compiler/source/src/lexer.c`
  - Usually no token changes needed because `num` is an identifier keyword by name; only touch if keywords are tokenized specially.

### 7) Docs/syntax references (keep consistent)
- Update syntax/reference docs where numeric types are listed (if present in repo docs used by users/tests).
- Keep examples consistent with new default (`num`) behavior.

## Implementation steps (one-by-one checklist)

- [x] **Step 1: TYPE_NUM plumbing (no semantic flip yet)**
  - Add `TYPE_NUM` to `VarType` enum (`ltng.h`).
  - Add type-name/keyword/conversion recognition (`num`, `tonum`) in `parser_sym.c`.
  - Add `TYPE_NUM` to name/default switches in `parser_stmt.c`, `parser_expr.c` (`var_type_name`), `codegen.c`.
  - Add `num/tonum` recognition in parser conversion checks (no behavior change for existing types).
  - Build must stay clean (`-Wall -Wextra -pedantic -std=c99`).
  - Do NOT make `let x=5` become num yet.

- [x] **Step 2: `tonum/num` conversion support (explicit use)**
  - Parse/recognize `num(x)` and `tonum(x)` in all conversion paths.
  - Implement folding and runtime/codegen conversion.
  - Add tests for `num(...)`/`tonum(...)`.

- [x] **Step 3: Make parser_expr NUM-aware (no default inference flip)** (broad pass done; monitor edge cases during rollout)
  - Treat `TYPE_NUM` as numeric in identifier typing, arithmetic/comparison/mod/div, unary ops, ++/--, and string-concat numeric context checks.
  - Ensure NUM expressions stringify safely (no raw C double emitted into `char*` contexts).
  - Keep literal/variable default inference unchanged in this step.

- [x] **Step 4: Declaration rule (clarified)** (applied)
  - `let x = 5` / `let x = 3.14` => `TYPE_NUM` (mutable unlocked let declared with int/float value).
  - `let x = num` explicit type declaration => `TYPE_NUM`.
  - `const` remains concrete (`int`/`float`).
  - Literals remain `int`/`float` in expression typing.
  - Applied in `parser_stmt.c` (let inference paths) + `parser_sym.c` (`symbol_table_update` preserves NUM on int/float set).
  - Fixed blockers: NUM-aware return typing/analysis (`parser_stmt.c`), bitwise-xor integer coercion for NUM in parser_expr, fmod rewrite scan-back / string-subexpr % handling.
  - Intentional test updates: typeof int/float->num and NUM decimal-division/int64-double representation effects (13 suite-1 tests + 2 suite-2 tests updated).
  - Note: NUM is currently double-backed in expression emission (decimal division works; int64 overflow-wrap semantics are not preserved for NUM vars). Explicit `int` remains int64.

- [x] **Step 5: Division/modulo semantics for NUM**
  - `/` uses decimal path for NUM (literals remain int/float).
  - `%` uses fmod-style path for NUM.
  - Zero-division diagnostics preserved (runtime).

- [ ] **Step 6: Propagate NUM through remaining syntax** (in progress)
  - function params/returns, arrays, object fields, for-ranges/index checks, casts/conversions, builtins.
  - Fix every switch/default fallthrough.
  - 2026-12-08 increment: added NUM to array-elem compat/merge, index numeric check, call passthrough type allowlist, and some NUM format/cast paths in parser_stmt; suites green.
  - 2026-12-08 increment B: allowed TYPE_NUM in second `set` index numeric check (parser_stmt); suites green; committed.
  - 2026-12-08 increment C: NUM-aware for-range type selection (num wins), return/param numeric-compat checks, string-accepts-num lists, is_expr/elem-type checks in parser_stmt; suite1+suite2 green (pending commit).
  - 2026-12-08 increment D: codegen for-loop handles NUM/FLOAT ranges (double fmt/compare/step) instead of integer-only; suite1+suite2 green.
  - 2026-12-08 increment E: parser_expr NUM gaps fixed (array-literal numeric merge/wrap, ternary numeric promotion includes NUM, inc/dec on NUM vars uses double path); suite1+suite2 green.
  - 2026-12-08 increment F: parser_expr NUM propagation in float-result paths (call/func result typing treats NUM as numeric, array elem float access handles NUM, divmod wrapper uses double for NUM, numeric-right-side heuristics include NUM); suite1+suite2 green.
  - 2026-12-08 increment G: parser_stmt array compound-assign handles NUM element type (double read + fmod/float-div) for `set arr[i] += ...`; suite1+suite2 green.
  - 2026-12-09 increment H: parser_expr nested-array method fmt/cast paths handle NUM (push/insert/contains/indexof in nested-array access/chains); added runtime test `phase1_num_arrays_ranges` (NUM index access, elem assign, NUM for-range, postfix inc); suite1 PASS=261 suite2 PASS=360.
  - 2026-12-09 increment I: parser_stmt NUM gaps fixed (obj.field[i]= numeric fmt/coercion handles NUM, homogeneous-array coercion preserves NUM, locked-return numeric/string compat includes NUM); codegen interpolation float label fixed to `float`; suite1 PASS=261 suite2 PASS=360.
  - 2026-12-09 increment J: parser_stmt/expr NUM gap pass (write-method push/insert/contains/indexof numeric fmt handles NUM; array elem-type merge promotes int/float mix to NUM; exit accepts NUM; NUM-aware numeric literal/index checks in expr array indexing paths; some NUM fmt/cast paths in array method chains); suite1 PASS=261 suite2 PASS=360.
  - 2026-12-09 increment K: parser_expr NUM preservation pass (tofloat/tonum/unknown-call numeric-result paths keep NUM instead of downgrading to FLOAT where appropriate; string-multiply guard excludes NUM; NUM in conversion-result numeric branches); suite1 PASS=261 suite2 PASS=360.
  - 2026-12-09 increment L: numeric `/` and `%` now default to num/decimal result in expression typing (5/2 => 2.5); updated phase1_step5_inference expected for ternary mixed-numeric typeof -> num. Suite1 PASS=261 suite2 PASS=360.
  - 2026-12-09 increment M: untyped function params default to TYPE_NUM placeholder (not FLOAT) and effective_param_default_type treats NUM placeholders; updated phase1_step5_inference expected (id(num) numeric result). Suite1 PASS=261 suite2 PASS=360.
  - 2026-12-09 increment N: added runtime test `phase1_num_semantics.ltng` covering clarified num rules (literal typeof stays int/float; let int/float -> num; const stays concrete; num decl/assign; decimal division; tonum/num conversions). Suite1 PASS=262 suite2 PASS=360.
  - 2026-12-09 increment O (reverted): attempted to type dynamic `_ltng_add_sn` numeric-add as NUM but it broke string-concat inference (typeof add("a","b") became num) and regressed corpus/test_typeof_all; reverted to preserve existing string-typed dynamic-add behavior. Suite1 PASS=262 after revert.
  - 2026-12-09 increment P: unknown method-receiver fallback type changed from TYPE_FLOAT to TYPE_NULL in parser_stmt (safer default; avoids implying numeric). Suite1 PASS=262.
  - 2026-12-10 increment Q (reverted): marked unknown/untyped params as `has_dynamic_numeric` in string-concat context and typed numeric `*` sub-results as NUM. A/B comparison against a HEAD build showed identical behavior (`typeof(add(1,2))` still string, `mul(2,3)` already num, `mul("ab",3)` already 0), so the change had no net benefit and was reverted.
  - 2026-12-10 increment R: array literals built from bare identifiers now carry the variable's scalar type instead of falling back to TYPE_NULL, so arrays of `num` variables keep a NUM element type (`typeof(arr[i])` and arithmetic on elements are num). Added runtime test `phase1_num_operations` (mixed arithmetic, comparisons, unary minus, inc/dec, modulo, num params/returns, num-variable arrays). Suite1 PASS=262 (before new test) suite2 PASS=360.
  - 2026-12-10 increment S: resolved both documented propagation limitations. Call-site specialization now types `function add(a,b){return a+b}` as `num` when both actual args are numeric and `string` otherwise (`typeof(add(1,2))` => num). Array element types are propagated through function parameters for the `function f(a){return a[1]+a[2]}` shape (numeric arg elements => num, else string), and through function return values for array-literal returns (including `.copy()`/`.slice()` chains and `set` from such a call). Unknown element types still fall back conservatively. Extended `phase1_num_operations` and updated `test_typeof_all` expected. Suite1 PASS=263 suite2 PASS=360.
  - 2026-12-10 increment T: consistency audit of `num` across literals/`let`/`const`, `+ - * / %` and `set x op=`, decimal division, comparisons, unary/`++`/`--`, conversions (`num`/`tonum`/`toint`/`tofloat`/`tostring`/`tobool`/`tochar`), functions (params/returns, dynamic add, `-> num`), arrays (num-var literals, param/return propagation, `for..in`, interpolation), object fields, for-ranges, `switch`, `while`, truthiness, explicit `num` declaration/reassignment, and lock/immutability. Fixed two residual gaps: the IR type-name printer now reports `num` (was `unknown`) and the string-concat normalizer's numeric-var detection now includes `NUM`. Confirmed by design: object literal fields and literal-only arrays keep concrete `int`/`float` element types (matching existing expected tests), `const` stays concrete, mixed `+` chains containing a string remain concatenation (same as before for `int`), and `NUM` arithmetic beyond 2^53 uses double formatting (documented double-backed caveat). Suite1 PASS=263 suite2 PASS=360.

  - 2026-12-10 increment U: generalized dynamic-add call-site specialization beyond the exact two-param form. `detect_dynamic_add_params` now recognizes a paren-tolerant `_ltng_add_sn` tree over bare parameters (so `(a+b)` and `a+b+c` specialize like `a+b`: `num` when all referenced actual args are numeric, else string). Fixed `optimize_add_concat` to compute operand end positions (no greedy paren scan) and synced `pos` after rewrites, fixing malformed C for parenthesized dynamic add (`return (a+b)`). Suite1 PASS=263 suite2 PASS=360.

  - 2026-12-10 increment V: fixed unknown-elem array-index arithmetic compile break and array-literal codegen split. In `parser_expr.c`, `- * / %` on dynamic string-backed unknown-elem array reads now coerce to numeric (`atof`) (one-shot flag for the right-side unknown-elem read; index-subexpr parsing saves/restores the flag) so forms like `a[1]*a[2]` compile and evaluate numerically. In `codegen.c`, array-literal element splitting treats `||` as C logical-or (not an element separator), fixing internal compiler error for `return [a[1],a[2]]` when elements contain generated comparisons/index code. Remaining conservative cases: array-param passthrough return (`idarr(a){return a}`) and unknown-elem typeof/index-pass/`a[1]+5` type specialization when element type is unknown. Suite1 PASS=263 suite2 PASS=360.

  - 2026-12-10 increment W: dedicated boxed-param/elem-type propagation pass. `infer_call_result_type` now propagates array/object passthrough types (not only scalars), and records the actual arg's array elem type for passthrough array returns. Added `FuncInfo.return_array_source_param` (copy/slice/array-literal returns derived from a single array param) so call sites can propagate the actual arg's elem type when the callee's elem type is unknown. Array-index detector now also matches single-element access (`return a[1]`) / same-param arr_get add forms for numeric specialization. Result: `idarr` preserves array identity+elem type, `idc/idslice/lit` preserve propagated elem type, `indexpass/firstplus` type as num when arg elem type is numeric. Suite1 PASS=263 suite2 PASS=360.

- [ ] **Step 7: Update/extend tests (both suites)**
  - Update existing tests whose expected behavior changes intentionally.
  - Add targeted NUM tests.

- [ ] **Step 8: Validate and sync**
  - Full suite 1 + suite 2 pass.
  - Rebuild/resync binaries via `source_code/builds/build.sh` and push in chunks.

## Progress log
- 2026-12-08: Plan created and clarified. Step 1 done (TYPE_NUM plumbing + keyword/conversion recognition, no semantic flip). Suite 1 PASS=258.
- 2026-12-08: Step 2 done (explicit `num()`/`tonum()` conversion paths in parser_expr/parser_stmt/codegen; explicit `let x = num` works; num arithmetic/div/mod smoke ok). Step 3 broad NUM-awareness pass applied in parser_expr/codegen (no declaration-inference flip). Added `development/tests/runtime/phase1_num_conversion.ltng`. Suite 1 PASS=259, Suite 2 PASS=360.

## Test plan (must add/update)

### Core NUM semantics
- `let x = 5; write(typeof(x))` => `num`.
- `let x = 3.14; write(typeof(y))` => `num`.
- `const z = 5; write(typeof(z))` => `int` (const stays concrete).
- `write(typeof(5))` => `int`; `write(typeof(3.14))` => `float`.
- `let x = num; set x = 5; set x = 3.14; write(x)` works.
- `let x = 5; write(x/2)` => `2.5` (num variable division is decimal).
- `num(5)`, `num(2.5)`, `num("2.5")`, `tonum("10")`, `tonum(true/false)` (per defined rules).

### Arithmetic/comparisons
- `+ - * / %` with num+num, num+int, num+float.
- unary minus, nested expressions, precedence.
- comparisons (`== != < > <= >=`) with mixed num/int/float.
- ++/-- on num variables.

### Declarations/assignment
- `let`, `const`, reassignment with `set`.
- type immutability interactions (especially when a var inferred as num gets int/float values).
- const flat-scope behavior still holds for num.

### Functions/containers
- num params/return values.
- arrays of num values, indexing, iteration.
- object fields holding num values.
- conversion calls inside expressions/strings.

### Regression/compat
- existing float/int explicit conversions still work (`toint`, `tofloat`).
- no regressions in string concat, arrays, objects, try/catch, GC tests.

## Risks / watchouts
- **Biggest risk:** emitting raw C `double` into string (`char*`) contexts (causes C compile failure like `const char *__ws = 5 / ...;`).
- Changing default numeric type will break existing tests that expect `int`/`float` typeof and integer division.
- Switch exhaustiveness warnings (`-Wall -Wextra -pedantic`) when `TYPE_NUM` added.
- Division/modulo behavior changes may affect existing runtime tests.
- Keep const/let flat-scope and GC fixes intact.

## Validation checklist
- `make clean && make -j4` in `source_code/compiler` (0 warnings).
- `bash development/tests/run_tests.sh` (suite 1) PASS.
- `bash development/tests2/run_tests.sh` (suite 2) PASS.
- `bash development/tests/run_all_suites.sh sequential` PASS.
- If compiler changed: resync binaries via `source_code/builds/build.sh` and push in chunks.
- Do not commit untracked debug dirs / `memory_test.md` / generated `_ir` artifacts.
