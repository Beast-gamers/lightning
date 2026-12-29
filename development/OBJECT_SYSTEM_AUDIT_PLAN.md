# Object System Audit + Fix Plan

Date: 2026-12-28

## Scope / user direction

- Object literal declaration is JSON-style (quoted keys, `:` separator, JSON scalar/array values, nested objects).
- Do **not** support `set x.a to 5` syntax for field mutation.
- Add/support **`set x.a = 5`** (and nested field path via `=` assignment) as the field-mutation form.

## Current state (confirmed)

Implemented:
- JSON-style object declaration parsing (`source_code/compiler/source/src/parser_stmt.c`).
- Removed synthetic `obj` field and special `default` property handling (`source_code/compiler/source/src/parser_sym.c`).
- Nested JSON object literals + chained read access (`o.a.b`) in parser/codegen/interp.
- Whole-object reassignment by literal works (`set o = {"a": 2}`).

## Audit findings

### P0 — correctness / broken behavior

1. **Plain object field access when object is passed as function param is wrong (silent empty output, interp+native).**
   - Repro:
     ```ltng
     function getName(p) { return p.name }
     let p = {"name": "Ada"}
     write(getName(p))
     ```
   - Observed: empty output (`rc=0`) in both `--run` and native.
   - Likely cause: plain object vars are flattened (`p__name`) and backing ds value is `"object"`; param passing loses schema/handle context.

2. **Object return is broken in interpreter (native works).**
   - Repro:
     ```ltng
     function make() { return {"name":"Ada"} }
     let p = make()
     write(p.name)
     ```
   - Observed: interp prints `null`; native prints `Ada`.

3. **Object equality is wrong (content ignored).**
   - Repro: `{"x":1} == {"x":999}` returns `true` (interp+native).
   - Cause: object backing value is always `"object"`.

4. **Duplicate keys are inconsistent.**
   - Repro: `let o = {"a":1,"a":2}`
   - Observed: interp accepts (last wins => `2`), native fails C compile (`redefinition of o__a`).
   - Desired: clean compile-time/parse error.

### P1 — missing feature (requested next)

5. **Field mutation not supported.**
   - `set o.a = 2` currently errors: `Unsupported object field assignment`.
   - User direction: support `set x.a = 5` form only; do not add `set x.a to 5`.

### P2 — consistency / representation

6. **Whole-object print is inconsistent/non-JSON.**
   - Interp prints `[object]`, native prints `object`.

7. **Plain-object runtime representation is split/incomplete.**
   - Plain object vars: flattened fields + backing `"object"` string.
   - Array-of-object elements: objh handle-backed.
   - This split causes param/return/compare/print problems.

## Fix plan (ordered)

### Phase A — field mutation (`set x.a = 5` only)

Goal: support JSON-object field assignment using `=` form only.

- Parser (`parser_stmt.c`): in `parse_set()` handle `IDENT '.' IDENT ('.' IDENT)* '=' expr` for object fields.
  - Resolve base object schema (`obj_lookup` on symbol cname).
  - Resolve nested field path by walking schemas (same flattening rule as reads: `base__a__b`).
  - Emit assignment to flattened field C symbol (or dedicated object-field set node) with type-checked/coerced RHS.
  - Support nested fields (`set o.addr.city = "X"`).
  - **Do not** accept `to` for object field paths.
- Codegen (`codegen.c`): emit correct store for object field symbol (string/int/float/bool/null/array/object as supported by schema/type). Reuse existing scalar/expr assignment emission where possible.
- Interpreter (`interp.c`): update both flattened env binding (`name__field`) and object value (`V_OBJ`) so reads/returns stay consistent.
- Tests:
  - `runtime/phase6_object_field_set.ltng` (`set o.a = 5`, string/bool/null/number updates, nested field update).
  - negative test: `set o.a to 5` remains unsupported.

### Phase B — duplicate key error (DONE)

- Parser (`parser_stmt.c`): detect duplicate key in `parse_object_literal_schema` (same object scope) and emit parse error.
- Add negative compile/runtime-parse test.

### Phase C — plain-object representation / param+return correctness (DONE)
- **Done (2026-12-28):** box known-schema plain object vars at call-arg boundary (parser arg emission) so dynamic `_ltng_objh_field(...)` sees a real handle; interp direct lowered `_ltng_objh_field` now reads V_OBJ fields / flattened fallback; interp lowered-call path allows `_ltng_objh_field` and `_ltng_v_*cstr*`; preserves V_OBJ/V_ARR (no stringify).
- **Done (2026-12-28, follow-up):** interp recovers object-typed let/set results that were stringified by lowered call wrapping (`"object"`/`[object]`) by retrying the lowered call and binding flattened fields; fixes object-return -> field access in `--run`.
- **Done (2026-12-29):** parser supports chained unknown-schema object field access (`p.addr.city`) by nesting `_ltng_objh_field(...)`; codegen declares nested object fields recursively for promoted globals.


Goal: make plain objects behave like real object values.

- Pick one representation (recommended: objh/handle-backed object value for plain vars too, while keeping flattened fields for fast/static access where needed).
- Ensure function params receive object value that supports `.field` access (native+interp).
- Ensure object-return path materializes full object in interp (fix null return case).
- Keep existing array-of-object behavior.
- Add regressions: param field read, nested param field read, object return in interp/native.

### Phase D — equality/print semantics (PARTIAL)

- **Done (2026-12-29):** fixed wrong-true object comparison for named object vars (`a == b` no longer returns true for different vars; native emits identity check for known object schema vars; interp compares V_OBJ/V_ARR by identity instead of numeric fallback). Interp whole-object print normalized to `object` (matches native).
- **Still open:** deep structural equality/content comparison not implemented; inline object-literal expressions now parse, but equality is identity-based and inline comparison formatting may fall back to numeric `0/1` in compiled path; define final semantics and add regressions.

## Acceptance criteria

- `set x.a = 5` works (interp+native); `set x.a to 5` does not.
- No silent wrong output for object param field access.
- Interp/native parity for object return and equality cases above.
- Duplicate JSON keys produce a clear error (not native C redeclaration).
- All 4 suites pass: Suite 1 native/interp, Suite 2 native/interp.
