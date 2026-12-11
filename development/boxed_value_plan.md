# Boxed Value Plan (Num/Dynamic Type Consistency)

## Goal

Make Lightning's dynamic typing rock-solid by using a uniform runtime value representation so type information travels with values across:
- variables
- function params/returns
- array elements
- object fields
- builtin/operator results

This removes the current class of ABI/type-propagation bugs (untyped params defaulting to string, array param/return mismatches, unknown-elem local typing drift).

## Current Problem (Why)

Current emitted C ABI is mixed:
- scalars mostly as `char*` strings
- arrays as `_ltng_ah*`
- objects as boxed handles/strings
- compiler tries to recover/specialize types statically (single-pass, incomplete)

Failures seen in probe (before full fix):
- `function fn(a){ let x=a[1] return x+1 }` => runtime/value typing drift (fixed runtime for numeric case, typeof still conservative)
- `id(a)->b[1]+b[2]` => local not inferred as array (compile error)
- `wrap(a){ return sum2(a)+1 }` => untyped param passed as `char*` to `_ltng_ah*` callee (ABI compile error)

## Target Runtime Representation

Introduce a tagged value:

```c
typedef enum {
    LTNG_V_NULL = 0,
    LTNG_V_INT,
    LTNG_V_FLOAT,
    LTNG_V_NUM,
    LTNG_V_BOOL,
    LTNG_V_STRING,
    LTNG_V_CHAR,
    LTNG_V_ARRAY,
    LTNG_V_OBJECT
} LtngVTag;

typedef struct {
    LtngVTag tag;
    int64_t i;
    double f;
    char *s;        /* string/char payload (owned/arena-managed as appropriate) */
    _ltng_ah *arr;  /* array handle */
    _ltng_objh *obj;/* object handle */
} LtngValue;
```

Notes:
- Start with a simple struct (by-value) for clarity; optimize later if needed.
- Keep existing handles (`_ltng_ah`, `_ltng_objh`) and GC/arena integration.
- `LtngValue.s/arr/obj` ownership must follow existing arena/GC rules (explicit helpers).

## Core Helpers (Runtime)

Add constructors/getters in `codegen.c` runtime emission:

- `LtngValue _ltng_v_null(void)`
- `LtngValue _ltng_v_int(int64_t)`
- `LtngValue _ltng_v_float(double)`
- `LtngValue _ltng_v_num(double)`
- `LtngValue _ltng_v_bool(int)`
- `LtngValue _ltng_v_string(const char*)`
- `LtngValue _ltng_v_char(const char*)`
- `LtngValue _ltng_v_array(_ltng_ah*)`
- `LtngValue _ltng_v_object(_ltng_objh*)`

Conversions/inspection:
- `int _ltng_v_is_num(LtngValue)`
- `double _ltng_v_as_num(LtngValue)`
- `int64_t _ltng_v_as_int(LtngValue)`
- `const char* _ltng_v_as_string(LtngValue)` (returns stable string / arena string)
- `_ltng_ah* _ltng_v_as_array(LtngValue)`
- `const char* _ltng_v_typeof(LtngValue)`
- `int _ltng_v_truthy(LtngValue)`

Operators/builtins (tag-dispatch):
- `_ltng_v_add(a,b)` (numeric when numeric, else string concat; preserves current semantics)
- `_ltng_v_sub/mul/div/mod/pow`
- comparisons (`== != < <= > >=`)
- `print/write` formatter
- `len/index/get/set` helpers

## Migration Strategy (Incremental, Safe)

### Phase 0: Prep (No behavior change)
- Add runtime `LtngValue` + helpers behind existing codegen emission.
- Add debug/validation helpers (`_ltng_v_typeof`, `_ltng_v_as_string`).
- Keep existing ABI untouched.

### Phase 1: Function ABI (highest impact)
- Change function signatures to pass/return `LtngValue` (or `LtngValue*` where needed).
- Update call emission, returns, indirect calls, builtins wrappers.
- Box/unbox at boundaries only where unavoidable (temporary adapters).
- Goal: fix param/return ABI mismatch class (`wrap(sum2(a)+1)`, passthrough chains).

### Phase 2: Locals/Temps
- Store dynamic locals as `LtngValue` (typed locals may remain optimized but must interop cleanly).
- Update assignment/read/write paths.
- `typeof(x)` reads tag directly (no inference guess).

### Phase 3: Arrays
- Store array elements as `LtngValue` (or boxed tagged entries) instead of raw strings.
- Update array get/set/push/pop/insert/remove/slice/copy/iterate.
- Preserve current 1-based indexing and index-0 rejection.

### Phase 4: Objects
- Store object fields as `LtngValue`.
- Update field get/set/method dispatch.

### Phase 5: Cleanup
- Remove old ad-hoc specialization hacks that become unnecessary.
- Keep only semantics-relevant optimizations.
- Simplify parser type fallbacks.

## Compiler Changes (by file)

- `source_code/compiler/source/src/codegen.c`
  - emit `LtngValue` runtime, constructors, converters, operators, dispatcher
  - change function signatures/call sites/returns
  - update variable/array/object emission

- `source_code/compiler/source/src/parser_expr.c`
  - emit boxed operations (`_ltng_v_*`) for dynamic expressions
  - simplify unknown-type handling (no string-forcing)

- `source_code/compiler/source/src/parser_stmt.c`
  - function decl/return/call typing aligned to boxed ABI
  - assignment/index/member paths emit boxed helpers

- `source_code/compiler/source/src/parser_sym.c` / `parser_internal.h`
  - FuncInfo/type metadata adjustments (or reduction) as boxed ABI lands

- `source_code/compiler/source/src/ltng.h`
  - type enums/AST fields only if needed (prefer minimal changes)

## Compatibility / Semantics to Preserve

- No syntax changes.
- `num` semantics unchanged (mutable int/float init => num; const stays concrete).
- `+` remains numeric when numeric, string concat when string context/value requires it.
- Arrays remain 1-based; index 0 throws runtime error (current behavior).
- Existing suite behavior must remain unchanged except intentional bug fixes.

## Regression Tests to Add

Add runtime regressions for the known hard cases:

- `nested_call_num.ltng`
  - `function sum2(a){ return a[1]+a[2] }`
  - `function wrap(a){ return sum2(a)+1 }`
  - numeric array arg => `num|8.5` (or project’s canonical numeric formatting)

- `passthrough_chain_array.ltng`
  - `function id(a){ return a }`
  - `function fn(a){ let b=id(a) return b[1]+b[2] }`

- `unknown_elem_local_num.ltng`
  - `function fn(a){ let x=a[1]; return x+1 }`
  - `typeof` and value both numeric-consistent

- `unknown_elem_local_mul.ltng`
  - `let x=a[1]; return x*2`

- `array_passthrough_elem_type.ltng`
  - `idarr/idc/idslice/lit/indexpass/firstplus` probe shapes

## Validation (Required, Sequential)

1. Build clean:
   - `cd source_code/compiler && make clean && make -j4`
   - must be zero warnings with `-Wall -Wextra -pedantic -std=c99`

2. Suite 1:
   - `bash development/tests/run_tests.sh`

3. Suite 2:
   - `LTNG_REBUILD=0 LTNG=<bin> bash development/tests2/run_tests.sh`

4. Memory/proofs:
   - `bash development/proofs/check_gc_safety.sh`
   - `bash development/tests/gc_invariant_check.sh`
   - `bash development/tests/memory_validation.sh full`

Never run suites concurrently.

## Risks / Controls

- **Risk:** ABI breakage across emitted functions/calls
  - **Control:** migrate in phases; compile with no warnings; run both suites after each phase

- **Risk:** GC/arena leaks or double frees with boxed values
  - **Control:** centralize ownership in value helpers; rerun gc invariants + valgrind/asan sweep

- **Risk:** Performance/verbosity regression
  - **Control:** keep fast paths for known numeric locals/ops; profile later

## First Implementation Slice (Recommended)

Start with **Phase 1 (Function ABI)** + minimal `LtngValue`:
- box/unbox at function boundaries
- keep existing local/array storage temporarily
- target fixing nested-call / passthrough ABI compile errors first

Then proceed to Phase 2/3 for full `typeof`/dynamic consistency.
