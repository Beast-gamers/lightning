# Native Array Model Plan

> **Status (Phase 5 complete):** Native array model implemented through Phase 5. Statically-known array params/returns use native `_ltng_ah*` ABI; array expressions/temps use tagged native handles; dynamic/indirect boundaries box/unbox at char* ABI. Named mutable locals remain `data/len/cap` with boundary conversions. Full suite green; UBSAN run; ASAN/valgrind env-blocked.

## Goal

Replace the current ah-pack string-handle transport for arrays with a **native array value model** in generated C/runtime, while preserving Lightning semantics and keeping the full native test suite green at checkpoints.

Current model (today):
- Named array locals: `char **name_data; int name_len; int name_cap;`
- Array expression/arg/return transport: `_ltng_ah { char **d; int len; int cap; }` heap object packed as `char*` via `_ltng_ptr_to_str` / `_ltng_str_to_ptr`.
- Many compiler paths emit ad-hoc pack/unpack/copy code.

Target model:
- Arrays are represented as a native runtime array handle/struct everywhere they are statically known as arrays.
- No decimal pointer-string encoding for array transport.
- Array temps, params, returns, assignments, and call args use typed native array values.
- Dynamic/generic `char*` boundaries remain explicit and boxed/unboxed only where required by the existing stringly runtime.

## Non-goals / constraints

- Do not break existing Lightning syntax or semantics unless a limitation is intentionally removed and documented.
- Keep `.ltng` -> C -> binary pipeline.
- Do not commit `development/code/*_ir` or debug dirs listed in AGENTS/working rules.
- The runtime ABI is currently `char*`-heavy. A full native model must either:
  1. introduce typed array ABI for statically-known array functions/params/returns, with explicit boxing at dynamic boundaries; or
  2. use a native handle object carried as an opaque pointer but no longer encoded as decimal string.
- Option 1 is the true native model; option 2 is a safer intermediate. This plan targets **Option 1**, with Option 2 as fallback/checkpoint.

## Current touch points (audit baseline)

Key files:
- `source_code/compiler/source/src/codegen.c` - runtime helpers, function signatures/returns, let/set/write/return codegen, indirect call dispatcher.
- `source_code/compiler/source/src/parser_expr.c` - array literal/call/index/method/copy/slice/chain expression emission; returns TYPE_ARRAY ah-pack.
- `source_code/compiler/source/src/parser_stmt.c` - let/const/set/return/arg/for-in array handling, call arg packing, array param pre-scan, append_arg_expr/build_call_cexpr.
- `source_code/compiler/source/src/parser_sym.c` - symbol/type helpers, stringy detection, expression normalization.
- `source_code/compiler/source/src/parser.h` / `parser_internal.h` / `ltng.h` - AST node fields, type enums, helper declarations.
- `development/tests/runtime/*array*` and full suite - regression coverage.

Current runtime helpers (codegen.c):
- `_ltng_ptr_to_str`, `_ltng_str_to_ptr`
- `_ltng_ah_pack`, `_ltng_ah_unpack`, `_ltng_ah_free`
- `_ltng_arr_*` data helpers

Current compiler patterns:
- Pack: `_ltng_ah_pack(name_data, name_len, name_cap)` returns `char*` decimal pointer string.
- Unpack: `char *__ahv=_ltng_ds_new(expr); _ltng_ah *__ah=_ltng_ah_unpack(__ahv); ... _ltng_ah_free(__ah); free(__ahv);`
- Array args: `append_arg_expr` emits `_ltng_ah_pack(...)` for plain ident vars; expression args emit ah-pack value.
- Array returns: set `_ltng_retval` to ah-pack string.

## Design

### 1. Native runtime array value

Introduce a native array handle as the canonical runtime value:

```c
typedef struct {
    char **d;
    int len;
    int cap;
    int refcount;   // optional phase 2; phase 1 can use copy/own conventions
} _ltng_arr;
```

Or keep `_ltng_ah` name initially and evolve it. Prefer a clear name (`_ltng_array`/`_ltng_ah`) and keep one canonical type.

API (phase 1, copy/own semantics, no refcount):
- `_ltng_ah *_ltng_ah_new(int cap)`
- `_ltng_ah *_ltng_ah_from_parts(char **d, int len, int cap)` (copy)
- `_ltng_ah *_ltng_ah_from_parts_move(char **d, int len, int cap)` (take ownership, optional)
- `char *_ltng_ah_to_string(_ltng_ah *h)` for write/concat/debug
- `char *_ltng_ah_box(_ltng_ah *h)` and `_ltng_ah *_ltng_ah_unbox(const char *s)` only for dynamic/generic char* boundaries
- `_ltng_ah *_ltng_ah_copy(_ltng_ah *h)`
- `void _ltng_ah_free(_ltng_ah *h)`

Important: **box/unbox is not decimal ptr-to-str**. If boxing is needed, use a magic-prefixed opaque handle string or a runtime registry entry that is safe under ds_new/dup/free conventions. Prefer direct pointer transport in typed contexts so boxing is rare.

### 2. Typed array ABI for statically-known arrays

For functions/params/returns known to be arrays at compile time:
- Param: ` _ltng_ah *_a_name` (or `_ltng_ah *name_ah` plus local unpack view)
- Return: `_ltng_ah *` for array-returning functions, or a dedicated return slot. Better: array-returning functions return `_ltng_ah*`; non-array functions keep `char*`.
- Locals: keep existing `char**/len/cap` for mutation-friendly local storage, but add a canonical view/handle conversion when needed. Alternatively move locals to `_ltng_ah*` only - simpler semantics but may affect indexing performance/codegen shape.

Recommended hybrid:
- **Named mutable local arrays** remain `data/len/cap` for existing mutation/index/set operations.
- **Array values/temps/params/returns** are `_ltng_ah*`.
- Convert at boundaries with explicit helpers.

This minimizes risk while making expression values native.

### 3. Compiler type tracking

Strengthen TYPE_ARRAY tracking:
- ASTNode/VarType already has TYPE_ARRAY; ensure all array-producing exprs set `result_type == TYPE_ARRAY`.
- Add explicit array-handle expr kind where useful (optional AST flag) to avoid string heuristics.
- Symbol table: distinguish array local storage from array value expr. No major symbol table redesign needed if boundary helpers are clear.

### 4. Expression emission

Update `parser_expr.c` so TYPE_ARRAY expressions emit `_ltng_ah*`-producing C expressions in native mode.

Cases:
- Array literal: build local temp data/len/cap, return `_ltng_ah_from_parts(...)` or `_ltng_ah_pack_native(...)`.
- Array variable reference in value context: return `_ltng_ah_from_parts(name_data, name_len, name_cap)` (copy) or a borrowed handle helper; semantics must match current copy/value behavior.
- Array-returning call: call returns `_ltng_ah*` directly.
- copy/slice/method chains: operate on `_ltng_ah*` temp, return `_ltng_ah*` for array-final or scalar for scalar-final.
- Index access: unpack/read from native handle.
- length: read handle len.

### 5. Statement emission

Update `parser_stmt.c` / `codegen.c`:
- `let/const/set` array from array expr: unpack/copy native handle into local `data/len/cap`.
- `return` array: return `_ltng_ah*`.
- `write` array: format using `_ltng_ah_to_string` or iterate handle.
- for-in: iterate handle/native array.
- function args: pass `_ltng_ah*` for array params.

### 6. Dynamic boundaries

The risky part: dynamic/unknown/any/object/stringly contexts.

Rules:
- If target is statically TYPE_ARRAY, use native `_ltng_ah*`.
- If target is dynamic/generic char*, box array as handle string/object with explicit type tag only through controlled runtime helpers.
- `typeof` should return `"array"` for boxed array handles.
- String concat/write should stringify boxed/native arrays.
- Avoid implicit ds_new on raw pointers.

Fallback during migration: support both boxed handle strings and native handles in unpack helpers where safe.

## Implementation phases

### Phase 0 - Inventory and characterization (checkpoint)
- [ ] Inventory all ah-pack/unpack/arr copy emission sites (grep + categorize).
- [ ] Add/extend runtime tests for array args/returns/chains/nested calls/for-in/write/concat/assignment.
- [ ] Capture baseline full suite green.
- [ ] Document current semantics that must be preserved (copy-on-pass where applicable, write-back for base/mutating methods, value-consumed temp behavior).

Deliverable: this plan + test baseline.

### Phase 1 - Native runtime helpers (no semantic change)
- [x] Add native handle helpers in `codegen.c` runtime.
- [x] Keep old helpers as compatibility wrappers.
- [x] Add `_ltng_ah_is_handle`/safe unbox logic if boxed form remains (tagged `__ltng_ah:<ptr>`, legacy decimal compat).
- [x] Unit/runtime smoke tests for helper behavior (full suite green).

Checkpoint: full suite green.

### Phase 2 - Native array expression temps
- [x] Make TYPE_ARRAY expression emission consume native handle temps via `_ltng_ah_unbox` (boxed char* boundary preserved).
- [x] Replace `char *__ahv=_ltng_ds_new(...); _ltng_ah_unpack(__ahv); free(__ahv)` patterns in compiler codegen/expr/stmt paths with native `_ltng_ah_unbox` use.
- [x] Keep boundaries boxed where stmt/codegen still expects old char* handle.
- [x] Ensure concat/write/stringy detection handles native/boxed handles.

Checkpoint: full suite green.

### Phase 3 - Native array params/returns/calls
- [x] Update function signature/codegen for statically-known array params and returns.
- [x] Update call-site emission (`build_call_cexpr`, append_arg_expr, parser call paths).
- [x] Update indirect call dispatcher for array-typed signatures or add typed thunks.
- [x] Update object/variadic/dynamic boundaries (boxed char* at indirect/dynamic, native _ltng_ah* at direct known array ABI).

Checkpoint: full suite green.

### Phase 4 - Native locals/boundaries cleanup
- [x] Decide whether named array locals stay `data/len/cap` with boundary conversions (recommended first) or become `_ltng_ah*`. (Kept data/len/cap locals with boundary conversions.)
- [x] Remove old decimal ptr-to-str/str-to-ptr from array path (legacy decimal fallback removed from `_ltng_ah_unbox`; closure ptr helpers remain for closure captures).
- [x] Remove compatibility wrappers after all sites migrated (kept thin `_ltng_ah_pack/unpack` wrappers; no decimal array-handle path).
- [x] Simplify ad-hoc patterns (direct unbox/native ABI paths in place).

Checkpoint: full suite green.

### Phase 5 - Hardening/docs
- [x] Add regression tests for every former Item 14 caveat case (`development/tests/runtime/phase3_array_native_model.ltng` covers native ABI params/returns, call-returned arrays, copy/slice chains, for-in, string concat, indirect call boundary).
- [x] Run UBSAN; attempt ASAN/valgrind if environment allows. (ASAN/valgrind environment-blocked in proot/container; UBSAN run recorded in /tmp/opencode/ubsan2.log.)
- [x] Update `development/CHANGELOG.md`, `development/limitations.md`, `limitation_plan.md`, and any array docs.
- [x] Mark native array model status clearly.

## Risk areas

1. **String runtime ABI** - most dangerous. Raw pointer handles cannot be passed through ds_new/strdup/printf as strings.
2. **Indirect calls/closures/variadics** - dynamic call paths assume char* args/returns.
3. **Object fields / dynamic vars / typeof** - generic storage may need boxed array handles.
4. **Ownership leaks/double frees** - native handles have explicit lifecycle.
5. **Base-param write-back semantics** - must preserve UFCS/mutating behavior exactly.
6. **Performance/regressions** - copy-on-convert can be expensive; avoid unnecessary copies.

## Testing strategy

Run at every checkpoint:
```bash
bash development/tests/run_tests.sh
```

Add focused runtime tests:
- `development/tests/runtime/phase*_array_native_*.ltng`
- array arg pass/return/chain/for-in/write/concat
- array in dynamic-ish contexts supported by language
- nested function calls returning arrays
- copy/slice/method chains on temps and locals
- base-param mutating array methods vs value-consumed chains

Optional hardening (environment permitting):
```bash
bash development/tests/run_ubsan.sh
```

## Migration notes

- Prefer small, verifiable checkpoints. Do not big-bang rewrite parser+codegen+runtime in one commit.
- Keep compatibility wrappers until all call sites are migrated.
- Use grep audits after each phase: no `ptr_to_str` for array handles, no ad-hoc unpack patterns in migrated paths.
- If full typed ABI proves too invasive, land Option 2 (native pointer handle, no decimal string encoding, explicit boxing at generic boundaries) as a stable milestone and document remaining ABI work.

## Suggested first implementation slice

1. Add native handle runtime helpers + compatibility layer in `codegen.c`.
2. Convert parser_expr array-temp emission to native helpers behind an internal abstraction.
3. Convert codegen let/set/return/write/arg array paths.
4. Migrate function array param/return ABI last.

This gets the biggest correctness/value-model win early while controlling ABI risk.
