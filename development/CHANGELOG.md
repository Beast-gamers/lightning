## 2026-12-30 (Unquoted identifier object keys)

### Changed
- Object literals now accept unquoted identifier keys when they match variable naming standards (e.g. `{hi: 5, bye: 6}`), while still supporting quoted JSON-style keys.

### Added
- Regression: `development/tests/runtime/phase6_object_unquoted_keys.ltng`.

### Verified
- Suite 1 interp (`--run`): PASS=286 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=286 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-29 (Object bracket assignment no-schema fix)

### Fixed
- Bracket property assignment now works for no-schema/dynamic object handles too (e.g. object pulled from array/object-handle value): `set o["key"] = ...` updates handle in native and V_OBJ in interp (safe fallback when not V_OBJ).
- Bracket read condition loosened to allow string-key property access on non-array dynamic values.

### Added
- Regression: `development/tests/runtime/phase6_object_bracket_noschema.ltng`.

### Verified
- Suite 1 interp (`--run`): PASS=285 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=285 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-29 (JS-style object bracket property access)

### Fixed/Added
- Object keys with spaces/symbols are accepted safely (mangled in native codegen; interp naming aligned).
- JS-style bracket property access for schema-known objects: `o["x hi"]` read and `set o["x hi"] = ...` assignment (`=` form only) work in native and interp.
- Added regression: `development/tests/runtime/phase6_object_bracket_access.ltng`.

### Notes
- Bracket assignment is currently supported for schema-known objects (not no-schema/dynamic object handles).
- Bracket read emits `_ltng_objh_field` for no-schema object handles.

### Verified
- Suite 1 interp (`--run`): PASS=283 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=284 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-29 (Inline object literal expression parsing + equality regression)

### Fixed
- Parser: accept object-literal expressions starting with `{...}` in expression contexts (including write-arg expression path), enabling inline object literal comparison/parsing cases.

### Added
- Regression: `development/tests/runtime/phase6_object_equality.ltng` (named-object equality identity semantics).

### Verified
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-29 (Object equality/print consistency partial fix)

### Fixed
- Named object var comparisons no longer return wrong-true due to shared `"object"` backing (native emits identity check for known object schema vars).
- Interp: V_OBJ/V_ARR comparisons use identity (pointer) instead of numeric/stringified fallback.
- Interp: whole-object print now outputs `object` (consistent with native).

### Known issues (still open)
- Deep structural object equality/content comparison is not implemented.
- Inline object-literal equality expressions may be unsupported by parser.

### Verified
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-29 (Nested unknown-schema object field access)

### Fixed
- Parser: chained field access on unknown-schema objects now works (e.g. `p.addr.city`) by nesting `_ltng_objh_field(...)` calls.
- Codegen: promoted-global nested object field declarations are emitted recursively (fixes missing nested field decls).

### Verified
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-28 (Interp object-return field access fix)

### Fixed
- `--run`: object-typed assignments from lowered calls that were stringified (`"object"`/`[object]`) are recovered by retrying the lowered call, restoring object-return field access in interp (e.g. `make()` returning object then `p.name`).

### Verified
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-28 (Object param-field access partial fix)

### Fixed
- Known-schema plain object variables are boxed as object handles at call-arg boundaries, fixing plain-object param field reads in native and interp for the common case (`function getName(p){ return p.name }`).
- Interp: direct lowered `_ltng_objh_field(...)` now reads V_OBJ fields and falls back to flattened `<obj>__<field>` bindings; lowered-call dispatch allows `_ltng_objh_field` / `_ltng_v_*cstr*`; V_OBJ/V_ARR are preserved instead of being stringified.

### Known issues (still open)
- Interp: object return followed by field access can return `null` (`make()` returns object, native OK).
- Parser/semantic: nested dynamic param field access like `p.addr.city` on unknown-schema params is not supported.

### Verified
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0

## 2026-12-28 (JSON object duplicate-key error)

### Fixed
- Object literals now reject duplicate keys with a clear parse error (prevents interp/native inconsistency and native C redeclaration).

### Verified
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-28 (Object field set: `set x.a = 5`)

### Added
- Object field assignment via `=` form: `set x.a = 5` (including nested paths like `set o.addr.city = "X"`). `set x.a to 5` remains unsupported by design.
- `development/tests/runtime/phase6_object_field_set.ltng` (+ `.expected`).
- `development/OBJECT_SYSTEM_AUDIT_PLAN.md` (object-system audit findings and phased fix plan).

### Verified
- Suite 1 native: PASS=282 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=282 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (Nested JSON object literals)

### Added
- Nested JSON object values in object literals (e.g. `{"a": {"b": 1}}`) with nested field access (`x.a.b`).
- `development/tests/runtime/phase6_nested_json_object.ltng` (+ `.expected`).

### Fixed
- Codegen: emit/declare nested object fields recursively (including preamble global declarations).
- Interpreter: materialize nested object schemas recursively for flattened field access.
- Parser expression: drill down chained object field access for nested object schemas.

### Verified
- Suite 1 native: PASS=281 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=281 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (JSON object declaration syntax)

### Changed
- Object literals now use JSON-style syntax: double-quoted string keys, `:` separator only (no `=`), no trailing commas, and JSON scalar values (`string`/number/`true`/`false`/`null`) plus arrays.
- Removed special `default` property handling in object schema build.
- Removed synthetic `x.obj` field generation in object schema build.

### Added
- `development/tests/runtime/phase6_json_object_decl.ltng` (+ `.expected`).

### Updated
- Migrated existing runtime object-literal tests to JSON-style quoted keys/colons.

### Verified
- Suite 1 native: PASS=280 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=280 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (Phase 5 interp closure-arg fix)

### Fixed
- Interpreter: when a lowered call passed a captured named-nested function ref as an argument, `eval_node` incorrectly took the closure-construction path (matched `_ltng_cap_mkbox`) and returned the packed closure string instead of evaluating the call. Guarded closure-construction so it does not trigger for real lowered calls (`_ltng_v_null()` metadata present), and added indirect-call eval fast paths for robustness.

### Added
- `development/tests/runtime/phase5_closure_arg.ltng` (+ `.expected`) regression.

### Verified
- Suite 1 native: PASS=279 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=279 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (Phase 5 nested closure/capture fix)

### Fixed
- Fixed direct calls to captured nested functions by passing capture box args in codegen/parser call emitters.
- Fixed named function reference packing (return/let) to include capture boxes, preserving mutable captured locals across closure calls.

### Added
- `development/tests/runtime/phase5_nested_named_closure.ltng` (+ `.expected`) regression.

### Verified
- Suite 1 native: PASS=278 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=278 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (Phase 5 variadic fix + read/write flush)

### Fixed
- Fixed variadic call handling: codegen `emit_call_expr` now builds rest args as `char**` C strings (not `LtngValue*` array), and interp `call_func_node` now appends `call->rest_args` so statement-form variadic calls receive rest arguments.
- Fixed prompt-before-read buffering: `read` now flushes stdout before blocking (codegen/interp), and interp `write` flushes stdout after output.

### Added
- `development/tests/runtime/phase5_variadic_stmt_call.ltng` (+ `.expected`) regression.

### Verified
- Suite 1 native: PASS=277 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=277 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (Phase 1 type/conversion fixes)

### Fixed
- Fixed `null` literal handling in conversion-argument compilation (`toint/tofloat/tonum/tobool/tostring/tochar` paths): `null` no longer emits a bare C identifier (which caused native compile/internal error), and is handled as a typed null literal.
- `tobool(null)` / `bool(null)` now evaluate to `false` (interp + native).
- `toint/tofloat/tonum(null)` (and aliases) now raise clean `ValueError: cannot convert "null" ...` (removed double `ValueError:` prefix in interp/codegen messages).

### Added
- `development/tests/runtime/phase1_toint_null.ltng` (+ `.expected`) regression for null conversion behavior.

### Verified
- Suite 1 native: PASS=276 FAIL=0 SKIP=0
- Suite 1 interp (`--run`): PASS=276 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interp (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-27 (Phase 0 testing infrastructure completion pass)

### Changed
- Updated `development/TESTING.md` to match current reproducible runners (`development/tests/run_tests.sh`, `development/tests/run_tests_interp.sh`, `development/tests2/*`, `run_all_suites.sh`), env vars, and current baseline.
- Updated `development/PHASE_STATUS.md` current-state section and marked Phase 0 as complete (100% scope) with latest verified suite totals.
- Added `development/index.md` mapping documentation/planning files to their purpose.

### Verified
- Suite 1 native: PASS=274 FAIL=0 SKIP=0
- Suite 1 interpreter (`--run`): PASS=274 FAIL=0 SKIP=0 FALLBACKS=0
- Suite 2 native: PASS=360 FAIL=0 SKIP=0
- Suite 2 interpreter (`--run`): PASS=360 FAIL=0 SKIP=0 FALLBACKS=0

## 2026-12-05 (Tier 4 item 19 - cleanup sweep UB fix)

### Fixed
- Fixed UB in `_ltng_handles_cleanup()` (no post-free pointer comparison); cleanup now checks liveness before forced release and relies on release to remove from live registry.

## 2026-12-05 (Tier 4 item 19 progress - unified handle lifecycle)

### Changed
- Unified objh lifecycle with ah: added objh live-registry + magic + live checks in retain/release/unbox (prevents stale-handle double-release).
- Added end-of-program handle sweep cleanup (`_ltng_handles_cleanup`) for remaining live ah/objh handles (GC-like safety net) after locals/at/arena cleanup.

### Notes
- Refcounting remains the primary ownership model; this is a safety/unification step, not a full cycle-collecting GC.

## 2026-12-05 (Tier 4 item 18 hardening - obj-field array objh dispatch + ownership)

### Fixed
- Object-field array literals with object elements now box elements as objh handles (consistent with normal object arrays), enabling `x.a[i].field` / `x.a[i].method()` dispatch.
- Added expression dispatch for object-field array element field/method access (`x.a[i].name`, `x.a[i].method()`).
- Added statement-form base-param UDM write-back for object-field array elements (`x.a[i].method()` as statement, 1D).
- Fixed ownership: `arr_copy/arr_slice/arr_insert` now retain objh/ah handles after deepcopy (prevents double-free/leak on copied/sliced/inserted handle elements).

### Tests
- Added `development/tests/runtime/phase5_obj_field_array_obj.ltng` (+ `.expected`).
- Full suite: PASS=257 FAIL=0 SKIP=0

## 2026-12-05 (Tier 4 item 18 hardening - objh array-element UDM dispatch)

### Fixed
- Statement-form base-param UDM calls on array elements (`a[i].method(...)`) now write back to the array element (1D and N-D/jagged), matching base-parameter receiver semantics.

### Tests
- Added `development/tests/runtime/phase5_objh_udm_array_stmt.ltng` (+ `.expected`).
- Full suite: PASS=256 FAIL=0 SKIP=0

## 2026-12-02 (Tier 4 item 18 - arrays of objects / jagged dynamic arrays, practical)

### Changed
- **Object-handle runtime (item 18)**: added `_ltng_objh` runtime helpers and `_ltng_objh_field/_ltng_str` to box object field maps for array boundaries while keeping existing flattened object semantics.
- **Array/object boxing at store boundaries**: array literal `\x01` elements, push/set paths box known object vars to objh; inline object literals supported in array literals, push, and array set RHS.
- **Field access on array elements**: `a[i].x` read and `set a[i].x = .../to ...` write supported via objh unbox; ident-dot objh fallback for for-in element field reads.
- **Jagged arrays**: chained indexing on 1D arrays (`a[i][j]...`) with ah-unbox traversal and optional objh field access; existing rectangular multidim behavior preserved.
- **Dynamic semantics**: objh field reads treated as dynamic (TYPE_NULL, `array_access_used`) so `_ltng_add_sn` handles numeric/string `+`; `part_is_stringy` recognizes `_ltng_objh_field/_ltng_str`.
- **Array element ownership**: added `_ltng_elem_release/_ltng_elem_deepcopy`; arr set/insert/copy/slice deep-copy objh/ah handles and overwrite/remove/free release underlying handles to reduce leaks/UAF. `objh_free/objh_set/objh_copy` recursively release/deep-copy nested handle values; set paths copy-before-release to avoid self-assignment UAF.
- **UDM dispatch on array/object handles**: `arr[i].method(...)` dispatches to known base-param UDMs for 1D array-element objh and dynamic fallback paths; for-in objh elements can call UDMs.
- **Jagged for-in element as array var**: for-in over arrays with ARRAY elem type now unboxes/reboxes ah handles into real array data/len/cap so element array ops (push/copy/slice/length/indexing) work and mutations write back.
- **Array methods on array elements**: `arr[i].copy()/slice()/length` and mutating methods (`push/pop/insert/remove/sort/reverse/contains/indexof`) supported on 1D indexed ah elements with write-back; statement-form `a[i].push(...)` supported.
- **Ah unbox read safety**: removed live-handle frees from read-only ah unbox paths in parser/codegen to prevent corruption of stored array/object handles; `let b = a[1]` copies jagged element safely.
- **Dynamic array-handle vars**: `set b = a[1]` allowed for TYPE_NULL/TYPE_STRING vars by storing ah handle in char* slot; dynamic ah indexing/field read supported on such vars.
- **N-level chained mutating write-back**: `a[i]...[k].method(...)` on jagged ah chains supports mutating/read array methods with compile-time unrolled write-back up the chain.
- **Scalar-to-array promotion**: any scalar var (int/float/bool/string/null) can be set to an array handle (`set b = a[1]`) by promoting to a dynamic char* slot; runtime scalars are char*-backed in C codegen. Valgrind/UBSan clean on phase5 jagged/objects.

### Tests
- Added `development/tests/runtime/phase5_arrays_objects_jagged.ltng`.
- Full suite: PASS=253 FAIL=0 SKIP=0 (after ownership fixes: deepcopy-on-store and handle release in array runtime)

## 2026-12-03 (Array alias semantics)

### Changed
- **Array assignment aliasing:** `let y = x` and `set y = x` for array variables now alias (share backing) instead of deep-copying. Mutations through either variable are visible to the other. Use `x.copy()` / `x.slice()` for explicit deep copies.
- Array vars are ah-backed in codegen to support shared aliasing; array param passing aliases.
- Updated tests expecting copy-on-assignment semantics (`phase3_arrays`, `phase5_arrays_objects_jagged`).

## 2026-12-03 (Tier 4 item 18 - object array fields, unlocked transitions)

### Added
- Object literal array fields: `let x = {a=[1,2,3]}` stores arrays as ah handles in object fields with ObjField array metadata/codegen support.
- Object array field access: `x.a[i]` read and `x.a.length` in expressions.
- Object array field mutating statement methods: `x.a.push/pop/insert/remove/sort/reverse/contains/indexof` with ah unbox/mutate/write-back.
- Object array field expression methods: `copy/slice/contains/indexof/pop/sort/reverse/push/insert/remove`.
- `set x.a[i] = ...` element assignment on object array fields.
- `set x.a = <array expr>` whole-field replacement on object array fields.
- `for (v in x.a)` iteration over object array fields.
- Unlocked transitions: `let` variables remain unlocked by default; `x.unlock()` clears dtype lock and array schema restrictions (`array_allowed_types`), enabling transitions like `[int,char]` -> mixed/other types and primitive<->array<->object reassignment.
- Runtime test: `development/tests/runtime/phase5_object_array_fields.ltng` (+ `.expected`).
- Runtime test: `development/tests/runtime/phase5_unlocked_transitions.ltng` (+ `.expected`).

### Changed
- Renamed `index_of` to `indexof` across compiler, tests, and docs.
- `phase1_locked_array_push_neg.ltng` / `phase1_locked_array_insert_neg.ltng` updated to `lock()` arrays, preserving locked-array rejection intent under unlocked-let semantics.

### Fixed
- Zero-initialized ObjField array metadata in object schema paths to prevent segfaults on object literals with array fields.

## 2026-12-02 (Tier 3 16/17/20 - targeted valgrind proof)

### Changed
- **Capture box ownership (16)**: `_ltng_cap_mkbox` dedupes per local slot and copies the initial value; capture boxes are tracked in `_ltng_cap_all` and freed by `_ltng_cap_cleanup` (with locals null-out to avoid double-free). Captured locals/params are locals-tracked to prevent frame leaks.
- **Runtime exc-save stack (16/17)**: pending `LtngExcSaved` records are runtime-pushed/popped and freed above target try-frame depth on throw/rethrow, fixing finally-override/throw-in-finally leaks. Try frames save/restore `exc_save_depth`.
- **Valgrind/tooling evidence (20)**: valgrind 3.26.0 installed. Targeted valgrind clean (`--leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect,possible --error-exitcode=99 --track-origins=yes`) for representative runtime cases including closures, exception declaration/inheritance, throw object literal custom, typed/multi-typed catch, catch ordering/scope, custom errors, nested rethrow, propagation, exit/finally control, finally exit-exc, finally throws, try/catch/else, and array return chains.

### Tests
- Full suite: PASS=252 FAIL=0 SKIP=0

## 2026-12-01 (Tier 3 16/17 hardening - practical completion)

### Changed
- **Ownership/lifetime hardening (16/17)**: restored cleanup-return rv tracking; array emit temps use `_ltng_arena_dsfmt` to remove longjmp leak windows; continued frame-aware arena/locals/array tracking coverage.
- **Docs**: limitation plan/status updated to reflect practical-scope completion of 16/17 with env-limited memory proof caveat.

### Tests
- Full suite: PASS=252 FAIL=0 SKIP=0

## 2026-12-01 (Tier 3 exception model - item 15 complete)

### Changed
- **Exception declarations/inheritance (item 15 done)**: added `exception Name extends Parent { fields... }` declarations, compile-time exception type registry, and inheritance-aware typed catch matching (`_ltng_exc_type_is_a`).
- **Declared exception throws**: `throw Name("msg")` works for declared exception types (and existing *Error/custom forms).
- **Custom fields**: exception-declared fields registered as exc extras and merged into catch schemas; standard+custom fields preserved through throw/rethrow/object-literal paths.

### Tests
- Added `development/tests/runtime/phase5_exception_declare_inherit.ltng`.

## 2026-12-01 (Tier 3 15/16 hardening - catch/locals/longjmp)

### Changed
- **Catch-bound locals tracking (16)**: catch var and catch field locals are tracked for longjmp/restore safety.
- **Longjmp leak fixes (16)**: throw int/float codegen uses stack buffers; strict_toint/tofloat/tochar avoid leaked ds_fmt before throw.
- **Assign/for-each locals tracking (16)**: track declare_here non-captured ds_new locals in codegen_assign and for-each; guard captured/declare_here to avoid closure UAF.
- **Dynamic catch-field fallback (15)**: unknown field access on catch-like schemas falls back to `_ltng_exc_extra_get`.

### Tests
- Full suite: PASS=251 FAIL=0 SKIP=0

## 2026-12-01 (Tier 3 exception model - custom fields)

### Changed
- **Custom exception fields (item 15 progress)**: thrown object literals and rethrown exception objects now preserve non-standard fields through runtime exception extra storage (`_ltng_exc_extra_*`). Catch schemas merge known custom throw fields, and catch binding reads custom fields from exception extras. `throw e` / bare rethrow preserve custom fields.

### Tests
- Added `development/tests/runtime/phase5_throw_object_literal_custom.ltng`.

## 2026-12-01 (Tier 3 memory audit - retval lifetime)

### Changed
- **Track/untrack function retval (item 16 progress)**: non-array function `_ltng_retval` is tracked for longjmp/restore cleanup and untracked before normal return to avoid double-free.

## 2026-12-01 (Tier 3 exception model - throw object literal)

### Changed
- **Throw object literal (item 15 progress)**: `throw {type = "...", message = "...", ...}` is supported; when type/message are present, exception fields are preserved through the rethrow path with safe defaults for missing fields.

### Tests
- Added `development/tests/runtime/phase5_throw_object_literal.ltng`.

## 2026-12-01 (Tier 3 memory audit - array locals tracking)

### Changed
- **Array locals frame tracking (item 16 progress)**: generated runtime tracks common array locals/params/variadic rest arrays in array frames; pop/restore frees elements and array storage.

## 2026-11-30 (Tier 3 memory audit - locals frame tracking)

### Changed
- **Value-tracked locals cleanup (item 16 progress)**: generated runtime tracks common ds_new locals/params/captures/for/catch/assign/param-schema-field declarations in locals frames; ds_set/append/slot_set update tracked pointers on realloc; frames pop on function/main return and restore on try/longjmp.

## 2026-11-30 (Tier 3 exception/cleanup progress)

### Changed
- **`throw e` preserves `value`**: exception rethrow now preserves `value` in addition to type/message/line/column/function/trace.
- **Runtime cleanup on exit/uncaught**: NODE_EXIT and uncaught exception paths call `_ltng_arena_cleanup()`.
- **Locals frame plumbing (16 prep)**: generated runtime has locals frame push/pop/restore hooks and ds_set/append/slot_set update hooks for safe value-tracked cleanup; tracking emission is being rolled out incrementally.

### Tests
- Updated `development/tests/runtime/phase5_throw_exception_object.ltng` to assert preserved `value`.

## 2026-11-30 (Tier 3 rotating/static buffer aliasing - architectural progress)

### Changed
- **Frame-aware runtime arena (item 17, partial/architectural)**: generated runtime now uses `_ltng_arena_*` for temporary string allocations with function/main frame push/pop, statement resets, loop-condition resets, try/catch arena save/restore, and main-end cleanup.
- **Migrated temp helpers to arena**: `concat/concat_dyn`, `repeat/repeat_dyn`, `add_sn`, `ad/as/from_int/from_double`, `strict_tochar`, `ptr_to_str`, `ah_box`, `arr_pop/arr_pop_index`, `retbuf/retbuf_fmt` no longer use rotating static rings.
- **Return/exit arena safety**: function returns pop arena frame after computing return value; main returns clean up arena.

### Fixed
- **Callee/caller temp aliasing**: frame-aware arena prevents callee statement resets from freeing caller in-flight expression temps (fixes `phase1_step8_interaction` regression during redesign).
- **Test expectation correction**: `development/tests/runtime/phase1_div_zero_return.stderr` updated to the correct fuller stack trace.

## 2026-11-30 (Tier 3 limitation 12+13 - addressed)

### Changed
- **Deterministic `+` (string wins)**: any definite string literal/helper or typed string/char operand makes `+` concatenate; all-plain typed string/char vars concatenate; dynamic/unknown cases fall back to `_ltng_add_sn`.
- **Unknown for-in elem type stays dynamic**: prevents string-wins from breaking numeric accumulation over arrays with unknown element type.
- **Return array elem type propagation**: FuncInfo now tracks return array elem/allowed types for better for-in inference.
- **Stricter numeric-string heuristic**: `_ltng_is_num_str` rejects malformed multi-dot numeric strings.

### Added
- **Regression coverage**: updated `phase5_add_concat_deterministic` for typed-var determinism.

## 2026-11-30 (Tier 3 exception object model - stack alias)

### Added
- **`e.stack` alias**: catch exception objects now expose `stack` as an alias for `trace`.
- **Regression coverage**: `development/tests/runtime/phase5_exception_stack_alias.ltng`.

## 2026-11-30 (Tier 3 runtime buffer aliasing mitigation - partial)

### Changed
- **Increased rotating runtime buffer rings**: `_ltng_retbuf`, `_ltng_ad/_as/_from_*`, `_ltng_add_sn`, concat/repeat, array pop, ptr/array-handle helpers now use 64-slot rings (up from 32) to reduce aliasing/lifetime collision risk.

## 2026-11-30 (Tier 3 exception object model - partial)

### Changed
- **Preserve exception fields on `throw e`**: throwing a caught/exception-like object variable now preserves type/message/line/column/function/trace instead of degrading to `Error` with a stringified payload.

### Added
- **Regression coverage**: `development/tests/runtime/phase5_throw_exception_object.ltng`.

## 2026-11-30 (Tier 3 heuristic typing/coercion cleanup - partial)

### Changed
- **Stricter numeric-string heuristic**: runtime `_ltng_is_num_str` now rejects malformed numeric strings with multiple decimal points, preventing surprising numeric-add behavior in ambiguous `+` paths.

### Added
- **Regression coverage**: `development/tests/runtime/phase5_numstr_heuristic.ltng`.

## 2026-11-30 (Tier 3 + add/concat ambiguity - partial)

### Added
- **Deterministic string-literal `+` concat**: mixed `+` expressions now prefer string concatenation when a definite string literal or string-producing helper is present (e.g. `"5" + 5` -> `"55"`, `1 + "hello"` -> `"1hello"`), reducing Tier 3 limitation 12 ambiguity.
- **Regression coverage**: `development/tests/runtime/phase5_add_concat_deterministic.ltng`.

### Known caveats
- Typed string variables remain ambiguous in dynamic numeric-string contexts; runtime `_ltng_add_sn` still performs numeric-add when both operands are numeric strings to preserve existing accumulation patterns. Full typed-var asymmetry cleanup remains.

## Phase 5 — Named arguments, call validation, return-type checks, anonymous functions, closures, dynamic dispatch, variadics, and overloading (in progress)
- **Named arguments:** function calls support `name = value` arguments; named arguments can be reordered and mixed with positional arguments (positional args bind left-to-right to parameters not supplied by name). Works with default parameters.
- **Call argument validation:** compile-time errors for missing required arguments, too many arguments, unknown named parameters, and duplicate named arguments (safe placeholder emission prevents internal C compilation failures on bad calls).
- **Return-type validation improvements:** compile-time error for clearly inconsistent return types within a function (e.g. string literal vs numeric), with compatibility for numeric mixing and current variable pass-through return representation.
- **Anonymous functions:** `function(params) { ... }` expressions can be assigned to `let`/`const`, reassigned with `set`, called, used in expressions/arguments, returned, and passed as values.
- **Closures (capture):** anonymous/nested functions capture enclosing-scope variables (parameters and locals) with **shared, mutable** semantics (heap-allocated shared storage); mutations are visible to the closure, its creating scope, and other closures sharing the same captures. Closure values are encoded and supported across calls, returns, and passing.
- **Named function references:** existing named functions can be used as first-class values (e.g. `let f = add1`), assigned, passed, returned, and called via dynamic dispatch.
- **Dynamic dispatch:** runtime indirect-call dispatcher enables calling function values held in variables and parameters (including closures and named function references).
- **Return type annotations:** named functions may declare `-> type` return annotations (`int`, `float`, `string`, `char`, `bool`, `obj`, or `void`); return paths are validated (missing returns, void-return violations, type mismatches).
- **Variadic arguments:** trailing `...rest` parameter compiled to a dynamic array with hidden variadic ABI parameters (`_ltng_restc` / `_ltng_restv`); direct calls build a generated rest-array statement expression, indirect calls flatten arguments for runtime splitting.
- **Function overloading:** multiple functions with the same source name resolved by argument count (arity); duplicate signatures rejected, ambiguous calls reported.
- **Tests:** `tests/runtime/phase5_named_args.ltng` (+ `.expected`), `tests/semantic/phase5_missing_arg_neg.ltng`, `tests/semantic/phase5_too_many_args_neg.ltng`, `tests/semantic/phase5_unknown_named_arg_neg.ltng`, `tests/semantic/phase5_inconsistent_return_neg.ltng`, `tests/runtime/phase5_anon_functions.ltng` (+ `.expected`), `tests/runtime/phase5_closures.ltng` (+ `.expected`), `tests/runtime/phase5_closure_mutable.ltng` (+ `.expected`), `tests/runtime/phase5_named_func_refs.ltng` (+ `.expected`), `tests/runtime/phase5_nfr_self_ref.ltng` (+ `.expected`), `tests/runtime/phase5_indirect_call_in_expr.ltng` (+ `.expected`), `tests/runtime/phase5_variadic.ltng` (+ `.expected`), `tests/runtime/phase5_overload.ltng` (+ `.expected`), `tests/runtime/phase5_return_types.ltng` (+ `.expected`), `tests/semantic/phase5_variadic_neg.ltng`, `tests/semantic/phase5_return_mismatch_neg.ltng`.
- **Fixes (edge cases):** fixed indirect/dynamic call emission in numeric-expression contexts (correct `__ltng_call_indirect` form for callable-identified function values, preventing generated C/internal compile errors); fixed named function reference resolution to include in-scope functions not yet linked in the AST (e.g. self-reference inside a function body). Also fixed exception trace field truncation in catch binding and related codegen snprintf/buffer issues found during validation.
- **Fixes (expression typing/codegen):** preserved string-typed call results in expression collection via callee return-type inference (avoids wrapping string-returning/variadic calls in `atof`), fixed string concatenation to use runtime string concatenation for string parts and numeric addition (`_ltng_add_sn`) for numeric parts, recognized variadic/string-returning call results as stringy concat parts, and enlarged concat/part buffers to avoid truncating long statement expressions (e.g. nested variadic calls in `+` expressions).
- **Fixes (compiler source):** added missing `variadic_name` handling to AST/function metadata and call lowering, consulted pre-scanned signatures for variadic flags on forward/cname-resolved calls, and ensured argument validation still runs on no-match overload resolution paths.
- **Suite:** PASS=147 FAIL=0 SKIP=0 (`bash tests/run_tests.sh`, native compile+execute validation).

# Changelog

All notable changes to the Lightning project in this development effort are documented here.

## [Unreleased]

### Native array model (Phase 1-5 complete)
- **Phase 1-2:** Tagged native array handles (`__ltng_ah:<ptr>`) with `_ltng_ah_new_copy/_box/_unbox/_to_str`; array expression temps unpack via `_ltng_ah_unbox`; direct `_ltng_ah_unbox` consumption replaced `ds_new+unpack+free` patterns.
- **Phase 3:** Statically-known array params are `_ltng_ah *_a_<name>`, array-returning functions return `_ltng_ah*`; direct call sites box/unbox at char* expression boundaries; `__ltng_call_indirect` unboxes array args and boxes array returns for dynamic ABI.
- **Phase 4:** Removed legacy decimal fallback from `_ltng_ah_unbox`; kept closure ptr helpers for capture encoding; named array locals remain `data/len/cap` with boundary conversions.
- **Phase 5 hardening:** Added `development/tests/runtime/phase3_array_native_model.ltng` regression test. Fixed parser_expr direct-call handling for unknown/array-returning calls with postfix `[` indexing and preserved raw simple ident args (atof/atoll unwrap) to avoid corrupting array handles across indirect/dynamic boundaries. Fixed numeric multiply normalization guard to avoid treating numeric `*` as string repeat. UBSAN run clean (PASS=242 FAIL=0 SKIP=0); ASAN/valgrind env-blocked in proot/container.

### Changed
- Phase 1 Step 5 (completed): preserved `bool` typing in more covered inference paths (including bool variable propagation) so bool values can be typed/printed as `true`/`false` in those contexts; comparison/logical expressions still evaluate as `1`/`0` and infer as `int`, but now participate in numeric promotion in mixed expressions (e.g. `(1 < 2) + 0.5` → `1.5`); chained immediate/indirect call results are treated as dynamic string results in covered expression/sole-call/assignment paths; string conditions in `if`/`while`/`do-while` (including dynamic/untyped simple variable conditions) now use `tobool`-style string truthiness in covered paths (`""`, `"0"`, `"f"`, `"false"` are false; other non-empty strings true). Ternary expression conditions use the same truthiness semantics in covered cases, and ternary branch types are promoted/inferred (numeric promotion, dynamic/string handling) in covered contexts. Scalar compound assignment RHS is parenthesized during expansion to preserve precedence with complex RHS expressions (e.g. ternary). Logical `&&`/`||` now emit logical operations (not bitwise `&`/`|`) in comparison-chained conditions in covered contexts.
- Value-initialized `let` declarations (variables declared with an initial value, e.g. `let x = 5`) are now dtype-unlocked by default, allowing `set` to change their dtype/value. Dtype-only declarations (e.g. `let x = int`) remain locked by default; `const` declarations remain immutable/locked as before.
- Phase 1 Step 4 typing/inference: tracked parameter symbols (`is_param`) to preserve dynamic/untyped parameter behavior while allowing typed inference/returns for known-typed unlocked value-initialized locals (fixing regressions in typed arithmetic/return typing and mutable closure codegen paths affected by the lock-semantic change).
- Phase 1 Step 4 completed: default-typed parameters now drive body/expression typing without locking params; call results use pass-through call-site specialization for direct, nested/chained, method, sole-call, argument, and first-class/indirect calls; `typeof` uses the same specialized call-result typing. Homogeneous array element assignment preserves/coerces to the inferred element dtype instead of de-typing the whole array; compound element assignment is supported.

### Fixed
- Tier 3 item 14: complete practical first-class array-temp/expression-value support. Array literals/call-returned arrays/array-chain temps work in function args, `write`, let/const/set, return, for-in (including call-chain and parenthesized array expressions), and postfix chains (`[i]`, `.length`, `.copy()/.slice()`, array methods) in expression contexts. Parenthesized array ah-pack expressions now consume postfix chains (`(make().copy())[1]`, `((make().copy()))[3]`, etc.). Array-returning calls no longer eagerly stringify when no immediate postfix is consumed; they return ah-pack/TYPE_ARRAY so outer contexts can consume them. String-concat post-processing and `part_is_stringy` recognize ah-pack arrays and stringify them for readable concatenation. `append_arg_expr` handles non-identifier array expression args safely. Added/extended `phase3_array_literal_arg_and_call_index` runtime test.
- Tier 2 item 9: support `return [ ... ]` array literals, `return arr.copy()/slice(...)`, and `.length` on copy/slice/array-returning-call expression chains. Fixed write-arg copy/slice cleanup typo (`_fi/_i`). Added `phase3_return_array_literal_and_length` runtime test.
- Tier 2 item 10: base-param pre-scan now detects any `base.method(...)` call as array use, fixing UDM-on-base dispatch in nested base-param UDMs. Added `phase3_base_udm_array_receiver` runtime test.
- Tier 2 item 9: support `arr.copy()` and `arr.slice(...)` in `for (x in ...)` by emitting a declared temp array. Added `phase3_forin_copy_slice` runtime test.
- Tier 2: reject provably incompatible literal/char/object/array values in push/insert on locked numeric/bool arrays. Added semantic neg tests.
- Tier 2: multi-type catch syntax `catch (A, B e)` matches any listed exception type by exact `e.type`. Added `development/tests/runtime/phase4_multi_type_catch.ltng` (+ `.expected`).
- `cg_rewrite_divmod` now respects operator precedence for RHS operand boundaries and rewrites remaining tail div/mod ops, fixing miscompiled expressions like `10 / (b-c) + 1`. Added `development/tests/runtime/phase1_divmod_unusual_forms.ltng` (+ `.expected`).
- Strict runtime `tochar` trims whitespace and accepts whitespace-padded numeric char codes. Updated `development/tests/runtime/phase1_tochar_strict.ltng`.
- Typed-catch parse diagnostic now includes the unexpected token value. Added `development/tests/runtime/phase4_catch_ordering.ltng` (+ `.expected`); documented catch-all ordering in limitations.
- `tobool`/string truthiness now trims whitespace and matches `0/f/false` case-insensitively (runtime and literal conversion paths). Added `development/tests/runtime/phase1_tobool_case_ws.ltng` (+ `.expected`).
- Strict runtime `tochar` now throws `ValueError` on empty string input (runtime/compiled conversion path). Added `development/tests/runtime/phase1_tochar_strict.ltng` (+ `.expected`).
- Strict runtime `toint`/`tofloat` accept surrounding whitespace and whitespace-padded bool strings. Added `development/tests/runtime/phase1_conversion_ws.ltng` (+ `.expected`).
- Strict runtime `toint`/`tofloat` now accept bool strings (`true/false/t/f`) in variable/complex expression conversions. Added `development/tests/runtime/phase1_conversion_bool_vars.ltng` (+ `.expected`).
- Parser: scalar `set` compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`) now stop RHS collection at block-closing `}` at depth 0, fixing use inside `try`/blocks on a single line. Added `development/tests/runtime/phase1_divmod_compound_zero.ltng` (+ `.expected`).
- Runtime `toint`/`tofloat` on invalid numeric strings now throw `ValueError` in covered conversion-expression paths (instead of silent `atoll`/`atof` 0). Added runtime-invalid conversion and complex divisor subexpression guard tests; updated limitations/docs.
- Switch case labels now use full expression collection (`collect_expression_ex`), fixing conversion builtins and complex expressions in case labels. Added `development/tests/runtime/phase1_switch_case_conversion.ltng` (+ `.expected`).
- Multiple typed catches: `try` supports multiple `catch (Type e)` clauses; first exact type match runs, no-match rethrows (finally runs), sibling catches do not catch exceptions from other catch bodies. Added `development/tests/runtime/phase4_multi_typed_catch.ltng` (+ `.expected`).
- Typed catch filtering: `catch (Type e)` catches only when exception `type` matches exactly; mismatches rethrow (running finally as needed). Added `development/tests/runtime/phase4_typed_catch.ltng` (+ `.expected`).
- `exit` now unwinds pending `finally` blocks before terminating (evaluates exit code, runs finally cleanup, then exits); `NODE_EXIT` treated as always-exiting in return-path analysis. Added `development/tests/runtime/phase4_exit_finally.ltng` (+ `.expected`).
- Phase 1 Step 6/7 (completed): added conservative compile-time checks for provably incompatible locked/dtype-fixed assignments (including array/bool targets), string/char operands in `/` and `%`, unary numeric operators on string/char literals, and provably non-numeric array indices (string/char/bool/null literals and locked non-numeric simple variables) in expression/write/set contexts. Tightened return validation: void-function value returns rejected; missing return on some control paths rejected for annotated non-void functions; annotated return type mismatches rejected for provable literal/locked-variable cases; `NODE_TRY` always-exits handling made sound for return-path validation; locked-variable returns validated against annotated function return types. Dynamic/untyped pass-through behavior preserved.
- Phase 1 Step 5 (completed): fixed bool-to-bool inference loss in covered variable/expression paths; fixed comparison/logical promotion blocking in mixed numeric expressions; fixed chained immediate-call result typing/emission in covered expression and sole-call assignment paths; fixed `typeof`/interpolation handling for simple object field access (e.g. `$[typeof(o.n)]`) and added compile-time rejection for obvious invalid literal `toint`/`tofloat`/alias conversions in covered `typeof`/`interpolation fast paths; fixed prefix/postfix `++`/`--` typing/semantics for `bool`/string/dynamic operands in covered expression contexts; fixed `typeof` parsing/inference for complex direct and interpolation expressions involving conversion calls and general expressions (including float-literal/dot disambiguation in interpolation `typeof`); fixed numeric promotion of `toint`/`tobool` conversion results in mixed `int`/`float` expressions regardless of operand order (e.g. `1.5 + toint(3)`); fixed array `.length` emission/typing in expressions so equality/inequality comparisons (e.g. `a.length == n`) are treated as numeric comparisons instead of causing internal C compilation errors. Fixed numeric `+`, `-`, `*`, `/`, `%` subexpressions in string-concat contexts (including nested/complex expressions, mixed int/float, comparisons/logical results, conversions, and ternary branches) to infer/emit as numeric and stringify correctly, with type-aware add-vs-concat decisions for known string/char vars and dynamic runtime dispatch where appropriate; fixed numeric variable emission in such subexpressions; fixed ternary expression stringification in string-concat contexts; and fixed logical `&&`/`||` emission for comparison-chained conditions in covered cases.
- Fixed runtime/generated-code string truncation by replacing fixed-size emitted buffers with dynamic string storage/helpers (`_ltng_ds_*`, dynamic concat/repeat, dynamic formatting and rotating dynamic return/slot buffers) for variables, parameters, returns, reads, interpolated/assignment emission, and related covered paths. Validated against the reported large concatenated/repeated string case (534-char stored/compared value).
- Fixed indirect-call dispatcher to copy and mutate a local target buffer instead of mutating the caller's closure/function value, preventing captured-closure corruption on repeated dynamic calls.
- Fixed generated `read` handling to preserve prior EOF behavior for typed numeric reads (no spurious invalid-input failure on EOF) while supporting dynamic-length input.
- Fixed float modulo/comparison normalization in emitted numeric expressions (e.g. covered `x % 2 == 0` cases) and parser lowering to use dynamic string repeat/concat helpers.
- Made compiler diagnostics and scope storage partially dynamic: `ErrorState` now uses growable error/message/source-line storage, and `Scope` variable storage grows dynamically (reducing fixed-capacity failures in these paths). Many compiler-internal fixed limits/buffers remain (token/AST/identifier/expression/output capacities).
- Fixed Step 4 array element edge cases: deep (>3 indices) non-bare reads no longer overflow a 3-entry stack buffer; bool element set/push/insert emits valid string storage; negative indices use the live array length after push/pop (with OOB sentinel avoiding runtime double-adjustment); `typeof(arr[i])` inside string interpolation resolves like direct `typeof`; `typeof` rejects mismatched array index arity; string concat unwraps numeric conversion wrappers to preserve `a-!`-style string defaults.

### Added
- Phase 1 Step 6/7/8 semantic negative tests: `phase1_array_index_bool_neg.ltng`, `phase1_array_index_char_lit_neg.ltng`, `phase1_array_index_locked_string_neg.ltng`, `phase1_array_index_locked_string_write_neg.ltng`, `phase1_array_index_null_neg.ltng`, `phase1_array_index_string_lit_neg.ltng`, `phase1_array_set_index_string_neg.ltng`, `phase1_div_string_neg.ltng`, `phase1_locked_int_to_array_neg.ltng`, `phase1_locked_string_to_bool_neg.ltng`, `phase1_mod_char_neg.ltng`, `phase1_return_float_from_bool_neg.ltng`, `phase1_return_float_from_bool_neg2.ltng`, `phase1_return_locked_string_var_neg.ltng`, `phase1_return_try_catch_incomplete_neg.ltng`, `phase1_return_void_var_neg.ltng`, and runtime `phase1_return_try_catch.ltng` (+ `.expected`), `phase1_return_locked_compat.ltng` (+ `.expected`), `phase1_step8_boundary.ltng` (+ `.expected`), `phase1_step8_interaction.ltng` (+ `.expected`).
- Phase 1 Step 5 (completed): added/extended inference/promotion coverage `development/tests/runtime/phase1_step5_inference.*`, added `development/tests/runtime/phase1_step5_string_subexpr.*` (string-concat subexpressions with numeric/complex/ternary/comparison operands and logical conditions), and retained parser negatives `development/tests/parser/phase1_step5_typeof_conv_neg.ltng`, `development/tests/parser/phase1_step5_typeof_interp_conv_neg.ltng` (validating mixed bool/comparison promotion, chained call typing, string condition truthiness, `typeof`/interpolation field access, invalid literal conversion diagnostics in covered `typeof`/interpolation paths, ternary expressions, promotion matrices, nested/mixed expressions, conversions, inference across declarations/assignments/returns/args/conditions, complex `typeof`/interpolation expressions, conversion-promotion ordering, compound-assignment precedence, and numeric/string-concat subexpression behavior).
- **Ternary/conditional expressions (`cond ? expr : expr`)**: implemented in covered expression contexts with nested/right-associative parsing, branch/result type inference and numeric promotion, string/bool branches, and string-truthy/dynamic condition handling in covered cases.
- Phase 4 exception handling: `try`/`catch`/`finally`/`throw` with optional catch variable, custom error types (`throw CustomError("message")`), `error(type, message)`, bare rethrow inside `catch`, exception propagation through nested functions, and uncaught-exception reporting with a stack trace to stderr and exit status `1`.
- Phase 1 Step 2 follow-up runtime/semantic coverage for conversions and aliases in additional contexts (e.g. `development/tests/runtime/phase1_conversions_step2.*`, `development/tests/semantic/phase1_conversion_{alias,condition,array,nested}_neg.ltng`), with related corpus expectation updates where required.
- Phase 1 Step 3 (completed): division/modulo and overflow semantics. Runtime division/modulo-by-zero now throws `DivisionError: Division by zero` / `DivisionError: Modulo by zero` with traceback in covered contexts/forms (assignments/`let`/`set`, `write`, conditions, returns, call arguments, and for-loop step division) via runtime helpers/macros, parser-side divisor checks for simple operands, and codegen guards/rewrites. Fixed for-loop step division to error on zero step (instead of silent 0). Integer variable/read numeric parsing updated to 64-bit (`atoll`/`long long`) in covered paths. Overflow behavior defined/characterized (C/`long long` integer and `double` float arithmetic; no explicit overflow trapping). Added/updated tests: `development/tests/runtime/phase1_div_zero_{arg,condition,return,runtime,write}.*`, `development/tests/runtime/phase1_mod_zero_runtime.*`, `development/tests/runtime/phase1_overflow_semantics.*` (runtime div/mod tracebacks now report operator/divisor locations in updated paths).
- Phase 1 Step 4 (completed): distinct `int`/`float` semantics across key paths. Preserved typed numeric arithmetic for locked/static operands while retaining runtime dynamic `+`/concat dispatch for untyped/dynamic values; improved simple `return <var>` typing/inference for locked `int`/`float`/`bool` locals; extended `typeof` to accept general expression arguments and fixed typeof parsing for function-call expressions followed by operators (e.g. `typeof(f()+1)`); fixed object property-access expression type inference to use concrete field types (`int`/`float`/`bool`/`string`); fixed float modulo emission to use `fmod` semantics correctly and linked generated binaries with `-lm`; coerced annotated `-> int`/`-> float` function return values in emitted C to match declared numeric semantics; added array element type tracking infrastructure in symbol table/AST with propagation through literals, assignments/copies/slices, and push/insert/element updates. Latest increments: emit typed `int`/`float`/`bool` array element accesses in general expression contexts (arithmetic/comparisons/conditions/typeof/assignments, nested access in covered cases), normalize comparisons between numeric expressions and quoted numeric string literals, preserve raw/OOB string output for bare `write(arr[i])`/multidim element writes via a compatibility special-case, and type/lock for-each loop variables from inferred array element types for typed iteration/accumulation. Added/extended `development/tests/runtime/phase1_step4_int_float.*`, `development/tests/runtime/phase1_step4_float_mod.*`, `development/tests/runtime/phase1_step4_mod_zero_float.*`, `development/tests/runtime/phase1_step4_paths.*`, `development/tests/runtime/phase1_step4_array_elem.*`, `development/tests/runtime/phase1_step4_call_typing.*`, and `development/tests/runtime/phase1_step4_default_params.*`. Latest full native suite after Step 4 completion: **PASS=177 FAIL=0 SKIP=0** at that point; Step 4 call/parameter typing and array element runtime typing/OOB coverage are complete for covered paths. Current full native suite: **PASS=181 FAIL=0 SKIP=0**.
- Catch objects expose `type`, `message`, `trace`, `line`, `column`, `function`, `value`, and `obj`; catch variables are block-scoped and nested catches may reuse names.
- Call-site-aware stack traces: generated functions carry hidden call-site line/column arguments, and traces report the throw location plus each caller's call site.
- `finally` cleanup semantics for normal completion, `throw`, `return`, `break`, and `continue`; `return` in `finally` overrides a pending return/exception, and a new exception thrown in `finally` replaces a pending one.
- `try`/`catch`/`else` success block: `else` runs only when the `try` body completes normally, is skipped on `throw`/`return`/`break`/`continue`, requires a `catch`, runs before `finally`, and propagates exceptions thrown inside `else` outward while still running `finally`.
- Phase 4 tests: `tests/runtime/phase4_*.ltng` (try/catch, try/catch/else success and control-flow interactions, custom errors, finally control flow, finally throws, nested rethrow, propagation, uncaught, catch scope, and exception-path finally exits) plus `tests/semantic/phase4_*_neg.ltng` negative cases.
- Phase 5 first increment (default parameters): `tests/runtime/phase5_defaults.ltng` (+ `.expected`) covering numeric/string defaults and multiple defaults; `else_body` traversal added to return-type inference for the new `else` clause.
- Phase 5 notable-observation increments: immediate chained call syntax for general expression contexts (including conditions/arithmetic), sole RHS/`return`/`write` arguments, and standalone call forms (e.g. `maker()(5)`) plus improved sole-call result typing/codegen for numeric returns.
- Test harness support for optional `.exitcode` and `.stderr` expectations, and source-path normalization for stable traceback comparisons.
- `DEVELOPMENT_AUDIT.md`: initial repository and architecture audit, baseline status, risks, and limitations.
- `TESTING.md`: testing infrastructure documentation and conventions.
- `PHASE_STATUS.md`: phase-by-phase implementation and verification tracking.
- `tests/run_tests.sh`: reproducible test runner (builds compiler, runs categorized + corpus + negative tests, executes native binaries).
- Initial Phase 0 test infrastructure directories and smoke tests under `tests/` (lexer/parser/semantic/runtime/codegen/e2e/native/regression/adversarial).
- Phase 1 tests: `development/tests/runtime/phase1_types_smoke.ltng`, `development/tests/runtime/phase1_conversions.ltng` (+ `.expected`), `development/tests/runtime/phase1_numeric_promotion.ltng` (+ `.expected`), `development/tests/runtime/phase1_mixed_null.ltng` (+ `.expected`), and semantic negatives for invalid conversions, return mismatch, and literal div/mod-by-zero.
- Initial support for `tofloat(...)` and `tochar(...)` conversion-function recognition and partial handling in expression/type contexts.
- Support for explicit type declarations `let x = float` and `let x = char` (with default initialization).
- `limitations.md`: consolidated limitations/gaps for Phases 0–3.
- Phase 2 semantic/scope improvements: declarations allowed in control-flow blocks, switch cases, nested blocks, and standalone bare `{ ... }` blocks; variable shadowing support; inline block-local declarations in codegen; scope-aware unique C names for shadowed declarations.
- Phase 3 arrays and collections: dynamic array storage (`char **data` + `len`/`cap` with automatic reallocation); array methods `push`, `pop`, `pop(index)`, `insert`, `remove`, `contains`, `indexof`, `sort`, `reverse`; `length` property; array copy/assignment in `let`/`set` forms (`a`, `a.copy()`, `a.slice(...)`); for-each iteration (`for (x in arr)`); 1-based positive / negative-from-end / 0-invalid indexing preserved; numeric-aware `sort` for fully numeric elements; `write(arr.length)` reports numeric length; methods usable in `write()` and as statements.
- Intermediate representation (IR) pipeline: compiler emits `<source basename>.ltng_ir` after successful parsing and removes it after successful check/emit/compile when `--debug` is not used; with `--debug`, creates `debug/<source basename>/` containing `source.ltng`, `intermediete.ltng_ir`, `emitted.c` (when applicable), `logs.txt` (timestamped/staged compiler and C toolchain logs/messages, also printed to console at end), `compiler_log.txt` (best-effort Lightning source-to-emitted-C mapping with expression/codegen-level breakdowns such as conditions, RHS/values, bounds, indices, and arguments where available), and on successful native compilation a copied binary, debug-symbol binary (`.dbg`), object (`.o`), and assembly (`.s`) files. Debug C compilation/artifacts preserve real C compiler warnings/output.

### Changed
- Type tracking now distinguishes float values/literals as `TYPE_FLOAT` in key parsing/inference paths (previously merged to int in several cases).
- Type name reporting updated to use distinct `float` and `char` names (previously reported as `int`/`string` in merged representations).
- Assignment type compatibility adjusted to allow numeric (`int <-> float`) and `char <-> string` compatibility for backward-compatible behavior.
- Updated `code/t_null_set_type_change.expected` to expect `float` typeof for `3.14` (distinct float typing).

### Fixed
- Fixed a pending-exception save/restore leak when a `finally` block exited via `return`, `break`, or `continue` during exception unwinding by capturing the saved exception in a stack-local value instead of a global depth-indexed slot.
- Improved float variable handling in expression type inference to avoid incorrect type regressions in set/locked-variable checks for existing numeric cases.
- Compiler now returns a non-zero exit code when backend C compilation fails (instead of reporting failure and exiting successfully in some paths).
- Fixed object-literal `set` assignments to emit update semantics (not redeclarations) compatible with block-scope inline declaration behavior.
- Corrected declaration/reference handling for block-scoped and shadowed variables in key parse/codegen paths.
- Corrected array `slice(start, end)` runtime semantics to use 1-based start and 1-based exclusive end (with negative-index support), aligning behavior with documented examples.
- Phase 1 Step 2 conversion stabilization: consistent `tobool` handling for `"t"/"f"/"true"/"false"/"0"/""` (including runtime/complex/interpolation paths), corrected bool↔int/float conversion emission, corrected `tostring`/`string` of bool-typed/compiled results to `"true"/"false"`, fixed C string escaping in conversion/expression emission, recognized `const` alias conversion-call initializers (`int/float/string/bool/char(...)`), and fixed bool-ternary comparison normalization for runtime bool expressions vs `0/1`/bool literals.
- Improved sole-call RHS type inference and numeric codegen for inferred int/float function results (including calls with expression arguments), fixing incorrect string typing/invalid generated C in affected cases.
- Fixed chained immediate-call typing for sole `set` assignments to numeric-locked variables and added bounds/complexity guards for deep chained-call expression building (with compile-time rejection beyond internal limits).
- Fixed indirect/dynamic function-call emission in numeric-expression contexts and in-scope named function self-reference resolution for first-class function values.
- Addressed several compiler-source warnings in feasible paths (unused functions/parameters/variables, missing switch/default handling in key cases, label/declaration formatting issue, embedded-NUL format issue, const-correctness in helper path, and increased output/path buffer sizing in `main.c`); format-truncation warnings remain in complex expression/codegen formatting paths.

### Changed
- Rebuilt and synced multi-arch compiler binaries and universal/dist wrappers for Phase 1 Step 5 completion (`source_code/builds/bin/ltng*`, `source_code/builds/linux/compiler/dist/ltng_universal`, when available). Latest full native suite: **PASS=181 FAIL=0 SKIP=0** (`bash development/tests/run_tests.sh`, native compile+execute).

### Compatibility / Breaking changes
- `typeof` results are more precise for float values in covered cases (e.g. `3.14` now reports `float` instead of `int`). Existing programs/tests relying on previous merged reporting may need updates.

### Notes
- Work is in progress across planned phases; see `PHASE_STATUS.md` for current verification status and remaining limitations.
- Existing repository content and untracked user artifacts (e.g. `code/compiled/`) preserved.
