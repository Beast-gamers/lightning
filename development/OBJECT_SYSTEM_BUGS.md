# Object System Bugs / Gaps (Audit)

Date: 2026-12-30  
Scope: Lightning object literals, property access/set, schema/objh runtime bridging (native + `--run` interp), parser/codegen/interp.

## Status legend
- **BUG**: incorrect behavior / crash / wrong codegen / leak
- **GAP**: missing behavior / design limitation (not yet supported)
- **RISK**: likely to cause future wrong behavior; needs design decision

## Findings

### 1) FIXED — Memory leak in `parse_object_literal()`
- **Where:** `source_code/compiler/source/src/parser_stmt.c`, `parse_object_literal()`
- **What:** `ObjSchema schema` was deep-copied into registry via `obj_register()` but local `schema` was not freed on success path.
- **Fix:** `objschema_free(&schema)` before return.
- **Status:** fixed in `1c015bc` (4 suites green).

### 2) FIXED — Dot-then-bracket chaining fails for schema-known nested objects
- **Where:** `source_code/compiler/source/src/parser_expr.c`
- **What:** schema-known dot access drilled nested objects on `.` but did not handle a following string-literal bracket access (`["key"]`).
- **Fix:** combined dot/bracket chaining loop in schema-known path; added bracket chaining in no-schema objh_field path.
- **Regression:** `development/tests/runtime/phase6_object_dot_bracket_chain.ltng`
- **Status:** fixed in `21746fa` (4 suites green).

### 3) PARTIAL FIX — Dual representation desync (flattened fields vs objh handle)
- **Where:** schema-known object locals + call-boundary boxing (`parser_stmt.c` arg boxing), object set paths (`parser_stmt.c`/`codegen.c`/`interp.c`)
- **What:** schema-known locals are stored as flattened fields (`name__field`), while some paths box/pass as objh handles. Dot/bracket assignment for schema-known locals updates flattened fields only (no objh handle sync). No-schema bracket set mutates objh handle in place (no flattened sync). 
- **Impact:** same logical object can diverge depending on which representation is observed/mutated (especially after boxing/cross-boundary use).
- **Fixed (partial):** statement-call args (native codegen) now pass a real objh snapshot for schema-known plain vars and sync flattened fields back after call; interp AST call path passes `schema_object_val` and syncs mutated fields back; native `emit_arg_expr` now boxes schema-known vars as objh snapshots (fixes statement-call callee-visible mutation on native). Non-variadic direct expression calls (`build_call_cexpr`, e.g. `let r = bump(p)` / `write(bump(p))`) now wrap in a C statement-expression that holds temp objh snapshots, runs the call, syncs mutated fields back to flattened locals, and yields the result; interp evaluates this exact form natively (`try_eval_synced_cexpr`) without fallback, and lowered-call simple snapshots also sync back.
- **Regression:** `development/tests/runtime/phase6_object_call_mutate.ltng`
- **Still open:** caller-visible sync for variadic/indirect expression calls and inline AST statement-expr paths not routed through `build_call_cexpr`; canonical handle identity / general flattened<->objh sync rule (dot-set on flattened local does not update pre-existing objh handles and vice versa).

### 4) PARTIAL FIX (Phase 4A/4B) — Computed object bracket read/set supported
- **Where:** parser object bracket read/set, codegen set, interp stmt-expr eval (`parser_expr.c`, `parser_stmt.c`, `codegen.c`, `interp.c`, `ltng.h`).
- **Fixed (4A):** identifier string/char/param keys are supported for `obj[k]` read and `set obj[k] = expr` in schema-known and no-schema object cases; schema-known reads lower to flattened-field string results; untyped/param object args are synced through `/*ltngsync:` call wrappers.
- **Fixed (4B partial):** general string-typed key expressions are supported for object-known (schema-known / TYPE_OBJECT) targets (e.g. `o[getKey()]`, `o[a + b]`), with numeric-key guard to avoid stealing array/dynamic numeric indexing.
- **Fixed (4B continuation):** ambiguous untyped-param bracket read/set now dispatch at runtime on object (`__oh`) vs array (`__ah`) for computed keys (`o[k]`, `o[getKey()]`, `o[a+b]`, `set o[k]=v`, `set o["lit"]=v`), including TYPE_ARRAY-marked params. Native+interp use strict `strtod` full-string numeric index parsing for the array path (1-based, negative wrap, `0`/non-numeric/OOB -> `""` read / silent no-op set). Interp evaluates key/RHS via source slices to avoid C-wrapper traps; no-schema `set o.name = v` on untyped params preserves string RHS values. Regression: `development/tests/runtime/phase6_object_computed_key_ambig_param.ltng`.
- **Current limits:** canonical flattened<->objh dual-representation sync (Bug #3) remains partial; caller-visible array element mutation via untyped params still diverges (native copy vs interp shared V_ARR, pre-existing); no-schema bracket set on non-`V_OBJ` bases still falls back in interp (Bug #5); computed reads still type as dynamic/stringish (`TYPE_NULL` result).

### 5) GAP/RISK — Interp no-schema bracket set falls back for non-`V_OBJ` base
- **Where:** `source_code/compiler/source/src/interp.c` NODE_SET bracket-property path
- **What:** if base is not `V_OBJ` (e.g. boxed handle string form), interp returns `FL_UNSUP` (safe fallback to native compile path) instead of mutating handle form directly.
- **Impact:** no interp-native mutation for that representation; safe but slower and indicates representation split.

### 6) PARTIAL FIX — Equality semantics/printing
- **Where:** `parser_expr.c` (native expr equality/type), `interp.c` (`parse_cmp`, `vtos`)
- **What:** named schema-object var comparisons use identity (not deep/content equality). Interp compares V_OBJ/V_ARR by pointer identity. Whole-object print is `"object"`.
- **Fixed:** inline object-literal comparisons no longer print numeric `0/1`; comparison/logical result type is normalized to bool (`write({"x":1} == {"x":999})` -> `false`, `!=` -> `true`).
- **Regression:** `development/tests/runtime/phase6_object_inline_compare.ltng`
- **Still open:** deep structural equality not implemented (identity semantics remain).


### 7) RISK — No-schema bracket read typing is weak
- **Where:** `parser_expr.c` no-schema bracket read emits `_ltng_objh_field(...)`
- **What:** result type is left unknown/null-ish.
- **Impact:** downstream typing/casting may be overly dynamic or incorrect in edge cases.
- **Fixed (narrow):** whole-buffer `atof(<dynamic expr>) + <string literal|plain string ident>` lowering no longer miscompiles as numeric-then-concat (e.g. `get(p,"name") + "!"` / `+ bang` now yield `alice!` natively and in interp). Uses always-concat lowering (`_ltng_concat_dyn`) for this dynamic-left/string-right shape; plain ident RHS is accepted only when symbol is string/char and not followed by call/index/member suffix. Interp `parse_primary` also evaluates nested `/*ltngsync:*/` stmt-exprs (needed for parity when lowered forms are evaluated). Regression: `development/tests/runtime/phase6_object_computed_key_concat.ltng`.
- **Still open:** general dynamic/no-schema read typing remains weak; non-plain string RHS expressions (calls/member/index/paren string exprs) in this shape still need a structural/type-aware lowering.

### 8) FIXED (partial) — Duplicate-key recovery pollutes schema registry
- **Where:** `parser_stmt.c` duplicate-key handling in object literal schema parsing
- **What:** recovery parsed nested object temps and registered nested schemas under throwaway names.
- **Fix:** `register_nested` flag added to `parse_object_literal_schema()`; duplicate-recovery nested parse uses `register_nested=0`.
- **Status:** fixed in `81a4446` (4 suites green).

### 9) RISK — Unquoted key acceptance broader than "variable naming standards"
- **Where:** `parser_stmt.c` object key parse
- **What:** accepts `TOKEN_IDENT` or `token_is_name()` (excluding `true/false/null` as bare keys).
- **Impact:** may accept some keyword-name tokens depending on lexer classification, not strictly identifier-only.

### 10) GAP — Missing object features
- No property delete
- No property existence check (`in`/`has`)
- No iteration over keys/values/entries
- No computed property names in object literals
- No spread/merge
- No deep clone/equality helpers

## Quick repros (for confirmed bugs)

### Dot-then-bracket chaining (BUG)
```ltng
let o = {nested: {"x y": 1}}
write(o.nested["x y"])
```

### Inline object equality formatting/semantics (BUG/GAP)
```ltng
write({"x": 1} == {"x": 999})
```
Parses/evaluates, but output/semantics need final spec (currently not deep equality; formatting may be `0/1`).

## Recommended fix order
1. Fix dot-then-bracket chaining (and add regression) for nested schema-known objects.
2. Commit leak fix after full 4-suite verification.
3. Define and implement object equality/print semantics (identity vs deep) consistently.
4. Design/implement dual-representation sync rule for schema-known objects.
5. Add computed-key support (`o[k]`, `set o[k]=...`) if desired by language spec.


### 11) FIXED — Bracket property access on untyped params can miscompile
- **Where:** `parser_expr.c` array-index expression path for TYPE_ARRAY-typed params
- **What:** untyped params are often typed as TYPE_ARRAY; string-literal bracket access on them is currently rejected as `Array index must be numeric` in some paths. An attempted hook to treat string-key index as objh_field access miscompiled (codegen kept array param binding but body referenced object name), returning empty/wrong result.
- **Fix:** parser string-key bracket hook for array-typed params + dual native binding (array-handle + dynamic string local) so objh reads work.
- **Regression:** `development/tests/runtime/phase6_object_param_bracket.ltng`
- **Status:** fixed in `c97ec67` (4 suites green).

### 12) FIXED (callee-visible) — Dot field assignment on untyped/no-schema params unsupported
- **Where:** `parser_stmt.c` object dot-field assignment path
- **What:** `set o.x = 99` on an untyped/no-schema param produced `Unsupported object field assignment`.
- **Fix:** when base object has no known schema, emit runtime objh-handle mutation (`NODE_SET` with property key), same shape as no-schema bracket set; `=` only (`to` rejected).
- **Regression:** `development/tests/runtime/phase6_object_param_dotset.ltng`
- **Status:** fixed (local). Caller-side mutation visibility for schema-known flattened locals passed as boxed call args remains limited by Bug #3 (dual representation desync).
