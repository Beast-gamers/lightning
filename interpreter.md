# Lightning Interpreter Plan (`--run`)

## Goal

Add a `--run` mode that executes `.ltng` source directly (no generated `.c` file, no `cc` compile step for normal Lightning programs), with startup/throughput comparable to a fast script interpreter.

Target UX:

```sh
ltng --run file.ltng
# or via bolt wrapper
bolt --run file.ltng
```

## Current Pipeline (today)

`main.c` pipeline:

1. read source
2. lex (`lexer_init` / `lexer_tokenize`)
3. parse (`parse`) + semantic checks in parser/symbol table
4. write IR (`.ltng_ir`)
5. emit C to temp `/tmp/ltng_<pid>.c`
6. compile with `cc -static ... -lm` (or `--emit-c` / `--check`)

`--run` should reuse steps 1-3 and then execute directly.

## Key Constraint (important)

The current AST is partially **C-lowered** for expressions:
- many nodes store expression text in `ASTNode.value` as C snippets (e.g. `"1 + 2"`, runtime helper calls, GNU statement expressions)
- codegen emits those strings directly

Therefore a pure tree-walk over the current AST cannot evaluate all expressions as Lightning values. The interpreter must not depend on executing C strings.

## Recommended Architecture

### 1) Tree-walk interpreter backend (v1)

Implement a new backend in C (`interp.c` / `interp.h`) that executes AST nodes directly:

- `ltng_interp_run(program, errors, source_path, argv/args)` 
- statement dispatcher over `NodeType`
- expression evaluator returning tagged runtime values

This keeps the existing frontend (lexer/parser/symbol/type diagnostics) and avoids a C file/cc for normal programs.

### 2) Runtime value model

Interpreter-owned tagged value (separate from codegen runtime structs), matching language semantics:

- `INT`, `FLOAT`, `NUM`, `BOOL`, `STRING`, `CHAR`, `NULL`
- `ARRAY` (refcounted handle/value container, copy-on-write where semantics require)
- `OBJECT` (field map/handle compatible with object semantics)
- `FUNCTION` (AST ref + closure captures)
- exception/error value (type + message + fields/stack metadata as needed)

Memory management:
- deterministic RC/ownership for arrays/objects/strings/closures
- explicit release on scope exit / overwrite / unset
- no leaks (validate with valgrind/ASAN smoke)

### 3) Execution context

- scope stack / env frames (globals + function/block scopes)
- function table (top-level AST functions + overload metadata)
- control-flow signals: return, break, continue, exit(code)
- exception signals: thrown value/type + try/catch/finally handling
- source/line/col for runtime errors/tracebacks

### 4) Expression evaluation strategy

Do **not** evaluate C-lowered strings. Use one of these paths (A preferred):

- **A (recommended): structured expression representation for run mode**
  - extend parser to preserve interpreter-evaluable expression data (expression AST or token/slice form) for nodes used by `--run`
  - codegen remains unchanged
- **B (fallback): source-span evaluator**
  - use `v_sl/v_sc/v_el/v_ec` (and related spans) to extract original source text and evaluate via a small Lightning expression parser/evaluator
  - only where spans are reliable; fill gaps with A
- **C (not chosen): eval C strings via embedded C JIT (TCC)**
  - would require dependency not present; not preferred

Implementation note: start by supporting core expressions (literals, idents, unary/binary, calls, indexing, interpolation, conversions, typeof, islocked) and expand to full parity.

## `--run` CLI / Integration

- Add `--run` flag in `main.c` (and usage text).
- Flow: read/lex/parse/check errors as today; if `run_mode` call interpreter and return its exit code; skip IR/C emit/cc.
- Keep `--check`, `--emit-c`, debug behavior unchanged.
- `LTNG_BOLT` gate remains unless explicitly changed.

## Phased Implementation

### Phase 0 - Scaffolding
- add `interp.h` / `interp.c` and wire build (Makefile/build.sh)
- add `--run` dispatch in `main.c`
- run minimal program (`write("hi")`, exit code)

### Phase 1 - Core statements/expressions
- let/const/set/unset
- numeric/string/bool literals, identifiers
- arithmetic/comparison/logical/assignment-like expression semantics
- write/warn/read (read auto-declare/update behavior)
- if/while/do-while/for/break/continue/return/exit

### Phase 2 - Functions and data structures
- function defs/calls/returns, default args, variadics (as supported), overload resolution
- recursion
- arrays (literals/index/set/push/pop/insert/remove/sort/reverse/copy/slice/contains/indexof)
- objects (literals/field get/set/method-style where supported)

### Phase 3 - Errors and parity
- try/catch/else/finally/throw/error/warn
- typeof/islocked/interpolation/escapes
- lock/unlock semantics and type rules
- runtime error messages/traceback parity with compiled behavior

### Phase 4 - Performance
- avoid allocations in hot paths
- intern/small-string optimizations where safe
- fast path for ints/bools/common ops
- optional bytecode VM later if needed (tree-walk first)

## Testing

- Keep Suite 1 / Suite 2 green for normal compile path.
- Add `--run` mode tests:
  - mirror existing runtime tests by executing with `--run` (new harness mode)
  - parity tests: same program under compile+run vs `--run` => same stdout/stderr/exit
- Memory validation for interpreter runtime (valgrind/ASAN smoke).

## Future: `.c` Library Import (planned)

Goal: allow importing a `.c` file and calling its functions.

### Constraints
- Pure tree-walk cannot execute C source directly.
- Compiling on every startup causes startup hang (unacceptable).

### Approved plan (content-addressed cached native modules)

Do **not** compile on every run. Use a content-addressed cache:

1. **Resolve import**: read the `.c` source content (filename does not matter for identity; content does).
2. **Cache key**: hash of C content + compiler version/target + compile flags + ABI/version.
3. **Cache location**: internal directory (e.g. `builds/.ltng_cache/cmods/<hash>/` or user cache dir).
4. **Build once on cache miss**:
   - compile `.c` into a shared library (`.so`/`.dylib`/platform equivalent)
   - store metadata (hash, symbols, signature info)
5. **Cache hit**: skip compile, load existing compiled library.
6. **Link/load**:
   - compiled Lightning binary path: link against cached library
   - `--run` interpreter path: `dlopen` cached library and call via FFI bridge (marshaled Lightning values <-> C ABI)
7. **Rebuild only when content differs** (or toolchain/ABI changes).

Result:
- first use may compile (one-time)
- subsequent runs start fast (no compile hang)

### C-interop requirements to define later
- function signature declaration/binding syntax
- type marshaling (int/float/bool/string/array/object pointers/handles)
- ownership/lifetime rules across boundary
- safety/error handling for missing symbols/ABI mismatch

## Non-goals (initial `--run`)
- JIT/native code generation
- full C import support (planned via cached modules + FFI)
- replacing the C codegen backend
