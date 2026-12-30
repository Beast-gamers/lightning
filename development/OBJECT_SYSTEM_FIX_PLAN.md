# Object System Fix Plan

Date: 2026-12-30  
Status: planning (no code changes in this commit)  
Baseline: `ef86305` (dot property assignment on untyped params fixed)

## Scope

Remaining object-system bugs/gaps after `c97ec67` / `ef86305`:
- #3 Dual representation desync (flattened fields vs objh handle)
- #4 Computed bracket keys (`o[k]`, `set o[k] = ...`)
- #5 Interp no-schema bracket set fallback on non-`V_OBJ` base
- #6 Equality/print semantics (identity vs deep)
- #7 No-schema bracket read typing is weak
- #9 Unquoted key acceptance broader than strict identifier rule
- #10 Missing object features (delete/has/iteration/spread/deep clone)
- Carry-over: caller-visible mutation for schema-known locals passed as boxed call args (manifestation of #3)

This plan prioritizes correctness/parity and no-wrong-output. Any case that cannot be proven safe in `--run` must return `FL_UNSUP` (fallback) rather than wrong output.

## Current Architecture (relevant)

- **Schema-known locals** are represented as flattened C locals/fields (`name__field`, nested as `name__a__b`) plus object schema registry (`ObjSchema`).
- **No-schema/dynamic objects** are represented as objh handles (`_ltng_objh_*`) boxed as strings/values (`__ltng_objh:...`) and passed as `LtngValue`/string forms.
- **Call-arg boxing (Phase C)**: when passing a schema-known object variable to a call arg, `append_arg_expr` builds a fresh objh snapshot from flattened fields and passes it (`_ltng_v_from_cstr(_ltng_objh_box(__oh))`).
- **No-schema bracket/dot set** emits runtime objh mutation (native codegen `codegen_set` for `NODE_SET` with `array_index`; interp `NODE_SET` bracket path mutates `V_OBJ`).
- **Reads**: schema-known literal property access resolves to flattened field names at parse/codegen time. Dynamic/no-schema reads emit/interpret `_ltng_objh_field(...)`.
- **Interp**: evaluates AST; for some lowered expressions it pattern-matches strings (e.g. direct `_ltng_objh_field(IDENT, "FIELD")` literal-key forms). It falls back with `FL_UNSUP` when unsupported.

## Bug-by-Bug Plan

### #3 Dual representation desync (HIGH, correctness)

#### Problem
- Schema-known local is mutated by flattened-field assignment (works for schema-known paths).
- Same logical object may be passed as a fresh objh snapshot to callees; callee mutates objh handle.
- Caller never syncs flattened fields back from the boxed handle, so caller-visible mutation is lost.
- Conversely, if code mutates flattened fields after handle exists, handle is stale.

#### Root cause
`append_arg_expr` (`parser_stmt.c`) emits an inline snapshot:
- creates `_ltng_objh_new(n)`
- copies flattened fields into handle
- boxes and passes handle
- no temp handle identity retained, no post-call sync

#### Fix options
1. **Post-call sync for schema-known var args (minimal, safest first)**
   - For call statements/expressions where arg node is a plain variable with known `ObjSchema`, emit a temp boxed handle variable.
   - Pass that handle.
   - After call, sync handle fields back into flattened locals.
   - Pros: local change, preserves existing representation.
   - Cons: requires plumbing through call emission (both statement and lowered expr forms) and careful handling for nested objects.

2. **Canonical objh backing for escaped schema-known locals (medium)**
   - On declaration/boxing, create persistent `__objh_<name>` handle.
   - Keep flattened fields and handle in sync on every set.
   - Pass canonical handle (not snapshot) when boxing.
   - Pros: fixes aliasing/mutation identity.
   - Cons: more codegen/state; must update all set paths.

3. **Handle-first representation for schema-known objects (large/risky)**
   - Replace flattened canonical storage with objh.
   - Pros: single source of truth.
   - Cons: high regression risk across codegen/interp.

#### Recommended sequence
- **Phase 3A (minimal):** implement option 1 for statement-level calls first (`NODE_CALL` / direct call emit sites) with tests.
- **Phase 3B:** extend to expression-call/lowered-call argument emission (`append_arg_expr` / call expr builders).
- **Phase 3C:** if still fragile, move to option 2 for schema-known locals that escape (detected at parse/codegen time).

#### Code touchpoints
- `source_code/compiler/source/src/parser_stmt.c` (`append_arg_expr`, call arg build helpers)
- `source_code/compiler/source/src/parser_expr.c` (lowered call/stmt-expr arg emission paths that box objects)
- `source_code/compiler/source/src/codegen.c` (call statement emission sync hooks, if needed)
- `source_code/compiler/source/src/interp.c` (only if AST/call semantics need parity adjustments)

#### Tests
- `development/tests/runtime/phase6_object_param_dotset.ltng` already covers callee-visible mutation.
- Add: caller-visible mutation after call for schema-known local:
  - `function bump(o){ set o.x = 99 } let p = {x:1} bump(p) write(p.x)` => `99`
  - nested field mutation through call.
  - bracket-set mutation through call.
  - ensure no double-free/leak symptoms (ASan/valgrind where available).

#### Risks
- Double-sync or stale sync for nested objects.
- Expression-call contexts where post-call hook cannot be emitted safely.
- Interp/native parity (interp uses V_OBJ references; should already alias, but verify).

### #4 Computed bracket keys (HIGH, feature/compat)

#### Problem
Only string literal keys are supported (`o["k"]`, `set o["k"]=...`).

#### Root cause
Parser checks for `TOKEN_STRING` key token in bracket access/set paths and emits literal field/objh key.

#### Fix plan
- **Phase 4A (safe subset): string-typed identifier keys**
  - Accept `o[k]` / `set o[k]=v` when key expression is a simple identifier with resolved type `TYPE_STRING`.
  - Reject/leave existing numeric-index behavior unchanged when base is array index context.
  - Native: emit `_ltng_objh_field(obj, key_cstr)` / `_ltng_objh_set*(..., key_cstr, ...)` with non-quoted key.
  - Interp: extend direct/lowered objh_field handling to accept identifier/string-var keys (not only quoted literals); for NODE_SET bracket path resolve key var when marked computed.

- **Phase 4B (general expression keys)**
  - Allow general string expression key: parse expression into temp C string (`char*` ds temp) and use as key.
  - Must ensure evaluation order (base once, key once, RHS once for set).

- **Phase 4C (schema-known computed keys)**
  - Schema-known local has flattened fields only; computed key cannot map at compile time.
  - Options:
    - materialize temp objh from flattened fields for read; for write, mutate handle then sync back to flattened fields (depends on #3A/B).
    - or maintain canonical objh for escaped schema-known objects (#3C).

#### Code touchpoints
- `source_code/compiler/source/src/parser_expr.c` (all bracket-read sites: normal object, no-schema, param-array objh hook, chained access)
- `source_code/compiler/source/src/parser_stmt.c` (bracket set path)
- `source_code/compiler/source/src/codegen.c` (computed-key set emission; no quoting when key is runtime string)
- `source_code/compiler/source/src/interp.c` (`is_direct_objh_field_call` / lowered objh_field evaluators / NODE_SET bracket key resolution)

#### Tests
- `o[k]` read where `k` is string local.
- `set o[k] = v` where `k` is string local.
- computed key on no-schema/dynamic object (objh).
- computed key on untyped param object (dynamic) after disambiguation rules.
- computed key on schema-known object (after sync/materialization support).
- negative: numeric array index remains array access (`a[i]`).

#### Risks
- Array-vs-object ambiguity for untyped params (`TYPE_ARRAY` used as dynamic slot).
- Wrong double-evaluation of key/RHS.
- Interp fallback regressions if lowered pattern matcher not updated.

### #5 Interp no-schema bracket set fallback on non-V_OBJ base (MEDIUM, parity/perf)

#### Problem
Interp `NODE_SET` bracket path mutates only when base bind is `V_OBJ`; otherwise returns `FL_UNSUP`.

#### Root cause
Interp has no general mutation path for C-runtime objh handle string forms. Real handle lives in native runtime, not in interp heap.

#### Plan
- **Phase 5A:** keep safe fallback (no wrong output).
- **Phase 5B:** handle only interp-native representations safely:
  - if base is `V_OBJ` (already done)
  - if base is stringified object marker (`"object"`/`"[object]"`) and recoverable V_OBJ exists, mutate recovered object and write back bind.
  - if base is boxed interp handle sentinel that maps to interp V_OBJ, mutate it.
- **Do not** attempt to mutate opaque C `__ltng_objh:<ptr>` strings in interp; keep `FL_UNSUP`.

#### Tests
- no-schema bracket set on V_OBJ (must run in interp, no fallback).
- no-schema bracket set on boxed handle string form: native pass; interp fallback acceptable.

### #6 Equality/print semantics (MEDIUM, language decision)

#### Current behavior
- Schema-known object var equality in parser/native: identity by box/handle or current emitted logic.
- Interp compares V_OBJ/V_ARR by pointer identity.
- Whole-object print: `"object"`.

#### Plan
- **Phase 6A (spec decision):** define semantics explicitly:
  - identity (`===`-like) vs structural deep equality (`==`).
  - print shape (`object`, JSON, debug form).
- **Phase 6B (if identity remains):** document and add tests; ensure all representations agree (objh, V_OBJ, inline literals).
- **Phase 6C (if deep equality chosen):** implement deep compare for objh/V_OBJ/arrays/primitives with cycle guard; update native and interp in lockstep.

#### Recommendation
Keep identity for now (least breaking, matches current implementation) and document it; add deep-equality helper/function later.

### #7 No-schema bracket read typing weak (LOW/MEDIUM)

#### Problem
Dynamic objh field reads produce unknown/null-ish type, causing weak downstream typing.

#### Plan
- Add explicit "dynamic/object-field" result typing in parser/type system (or keep STRING/NULL but make coercion rules explicit).
- Ensure numeric/bool contexts use runtime conversion helpers consistently.
- Add tests for `toint(o["n"])`, string concat, bool conditions.

### #9 Unquoted key acceptance too broad (LOW, easy)

#### Problem
Object key parse accepts `TOKEN_IDENT` or `token_is_name()` except true/false/null.

#### Plan
- For unquoted keys, require `token_is_name` and reject `is_ltng_reserved` (matches variable naming standard).
- Keep quoted keys permissive (JSON string key).
- Add parser regression tests (reserved word unquoted key rejected; quoted key allowed).

#### Status
Small local prototype passed interp suites; rerun native suites before commit.

### #10 Missing object features (GAP)

Not bugs; schedule after correctness:
- property existence (`has` / `in` semantics decision)
- delete/remove key
- keys/values/entries iteration
- computed keys in object literals
- spread/merge
- deep clone / deep equality helpers

## Implementation Order

1. **3A** caller-visible sync for schema-known var args in statement calls (fixes common case of #3).
2. **3B** extend sync/identity to expression/lowered call paths.
3. **4A** computed string-typed identifier keys (read/set), native + interp-safe parity.
4. **9** strict unquoted key rule (with full suites).
5. **5B** interp non-V_OBJ bracket-set recovery only for recoverable interp-native objects.
6. **6A** semantics decision (identity/deep equality/print) then implement.
7. **10** features.

## Verification Checklist (per commit)

- `cc -Wall -Wextra -pedantic -std=c99` clean build.
- `bash development/tests/run_tests.sh`
- `bash development/tests/run_tests_interp.sh`
- `bash development/tests2/run_tests.sh`
- `bash development/tests2/run_tests_interp.sh`
- Clear `/tmp/opencode` after Suite 1 passes.
- For object fixes: add runtime regression(s) under `development/tests/runtime/` and expected output.
- Compare against `/tmp/ref_<case>.out` when parity is in question.
- No wrong output: if interp cannot prove semantics, return `FL_UNSUP` and fallback.

## Immediate Next Commit Candidate

**3A + 9**
- Add caller-visible post-call sync for schema-known object var args in statement calls.
- Tighten unquoted key reserved-word rule.
- Add regressions:
  - `phase6_object_call_mutation_visible.ltng`
  - `phase6_object_unquoted_reserved_key_reject.ltng` (parser/negative test as appropriate)
- Run all 4 suites.
