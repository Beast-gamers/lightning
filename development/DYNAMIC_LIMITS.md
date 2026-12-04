# Dynamic Limits Plan

This document outlines a practical, incremental plan to remove remaining fixed compiler/runtime limits in Lightning (`ltng`) after the runtime string-truncation fix and partial dynamic-limit hardening.

## Goals

- Eliminate fixed-capacity failures and silent truncation across compiler and generated runtime paths.
- Replace compile-time size assumptions with growable/dynamic storage where feasible.
- Preserve language behavior and keep the full test suite green at each step.
- Prefer incremental refactors with clear ownership/lifetime rules over a single risky rewrite.

## Current status (already dynamic / improved)

- **Generated runtime value storage is dynamic** in covered paths: locals/params/returns/reads, string concat/repeat, formatting, rotating dynamic slots/return buffers, and related emitted helpers (`_ltng_ds_*`, dynamic concat/repeat, dynamic read input).
- **Compiler structures partially dynamic**:
  - `ErrorState` errors/messages/source lines (`source_code/compiler/source/src/errors.c`, `ltng.h`)
  - `Scope` variable storage (`vars`, `vars_cap`) with dynamic growth (`parser.c`, `ltng.h`)
- **Lexer token buffer capacity is dynamic** (`tokens` array grows via realloc in `lexer.c`).
- **Still fixed / size-limited** (primary targets below): token/identifier/AST/value fields, object/function/param/capture/signature capacities, parser/codegen scratch and expression buffers, and generated runtime exception/trace stack/buffer limits.

## Inventory of remaining fixed limits (key targets)

### 1) Core token and symbol/AST string storage (`ltng.h`, widespread usage)

- `MAX_STRING_LEN` / `MAX_IDENTIFIER_LEN` constants still used broadly.
- Fixed struct fields:
  - `Token.value[MAX_STRING_LEN]`
  - `ASTNode.name[MAX_IDENTIFIER_LEN]`, `ASTNode.value[MAX_STRING_LEN]`
  - `ASTNode.variadic_name`, `captures[8][MAX_IDENTIFIER_LEN]`, `return_obj_base`, `for_var`, `for_start/end/step`, `array_index`
  - `VarEntry.name/cname/func_ref_cname`
  - `ObjField.name/value`, `ObjSchema.var/default_val`
  - `FuncBind.src/cname`
- Many parser/codegen sites assume fixed buffers (`strncpy`/`snprintf` with `sizeof(...)`, direct indexing, stack temporaries sized by these macros).

### 2) Fixed collection capacities

- `MAX_OBJ_FIELDS` (`ObjSchema.fields[MAX_OBJ_FIELDS]`, loops/copies capped)
- `MAX_FUNCBINDS` (`Scope.funcs[MAX_FUNCBINDS]`)
- `MAX_VARS` constant remains (scope storage is dynamic, but other paths/constants may still assume fixed behavior)
- `ASTNode.captures[8][MAX_IDENTIFIER_LEN]` fixed capture count and fixed name buffers
- Function parameter/argument/overload/signature and related compiler-side registries/tables (audit for fixed arrays and hard caps in `parser.c`, `codegen.c`, `ir.c`)

### 3) Parser/codegen scratch and formatting buffers

- Large number of stack buffers sized by `MAX_STRING_LEN`/`MAX_IDENTIFIER_LEN`/hardcoded sizes in:
  - `parser.c` (expression collection/building, interpolation, conversion emission, argument formatting, type/name resolution)
  - `codegen.c` (name mangling helpers, array/index/name formatting, runtime helper emission, IR/codegen logging, emitted C snippets)
  - `ir.c` and error/reporting helpers where applicable
- Format-truncation warnings indicate remaining bounded `snprintf` paths for generated names/expressions.

### 4) Generated runtime limits (emitted C)

- Fixed exception/function-trace storage and frame capacity in emitted runtime (`codegen.c` runtime prelude):
  - `LTNG_FN_MAX` and fixed arrays for function stack frames
  - fixed `_ltng_exc_type/msg/value/trace/func` buffers
- Other emitted fixed buffers (e.g. small helper temporaries) should be audited and converted where they can truncate user-visible data.

## Guiding principles

1. **Separate capacity growth from ownership changes**: making arrays grow is easier than changing struct field ownership from inline arrays to heap pointers.
2. **Introduce helpers first**: string/buffer/growable-array helpers reduce duplicated unsafe patterns.
3. **Migrate struct layouts carefully**: changing `Token`/`ASTNode`/`VarEntry` fields to heap-owned pointers requires explicit init/copy/free and clone semantics.
4. **Test after each phase**: run targeted cases plus `bash development/tests/run_tests.sh` frequently.
5. **Avoid semantic changes**: limit refactors should not alter language behavior except removing truncation/capacity failures.

## Audit update (current static limits found) — easiest → hardest

### E1. Fixed small char arrays (easy) — DONE
- `source_code/compiler/source/src/codegen.c:822` `_en[256]` truncates mangled names to 255 (fixed).
- `source_code/compiler/source/src/codegen.c` generated `_ltng_strict_toint/tofloat` `m[256]` truncates error message (fixed; uses dynamic `_ltng_ds_fmt`).
- `source_code/compiler/source/src/parser_expr.c` `_sbuf[256]`/`_idbuf[256]` interpolated string/identifier chunks (fixed).
- `source_code/compiler/source/src/parser_expr.c:3378` `_ab[4096]` is a fixed temp chunk in `_AL_APP`; output buffer grows, so not a hard output limit (low priority).

### E2. Runtime frame-depth stacks fixed at 256 (medium) — DONE
Generated runtime in `codegen.c` emits fixed frame arrays; push silently no-ops at depth >=256, causing pop/restore desync:
- `codegen.c:2635,2636` locals frames `[256]`
- `codegen.c:2648,2649` arena frames `[256]`
- `codegen.c:2653,2654` cap frames `[256]`
- `codegen.c:2664,2665` at frames `[256]`

### E3. 65536 buffer/floor/cap-tracking pattern (hard) — IN PROGRESS
370+ occurrences across compiler source (`parser_stmt.c` dominant, `parser_expr.c` 136, `codegen.c` 4, `parser_sym.c` 1): `malloc(65536)`, `&(int){65536}`, `expr_out_sz=65536`. Macros enforce min 65536 floor: `parser_stmt.c:5` `SNPRINTF_FULL`, `parser_sym.c:3` `BUF_SET`, `parser_expr.c` `SNPRINTF_FULL`. Many call sites pass `&(int){65536}` losing cap tracking. Needs systematic dynamic-buffer refactor.

**Progress:** Removed 65536 min-floor from `SNPRINTF_FULL`/`BUF_SET`; reduced 65536 initial allocs/caps to 256 growable defaults across compiler src. `SNPRINTF_FULL` is now cap-aware `(buf,cap,...)` and updates cap on every write with no 256-byte safety floor (compound-literal caps used where no tracked cap is needed; shared STMT_APPEND buffers like `*cexpr/*cexpr_cap` and `cidx/cidx_cap` pass real caps). `append_resolved_text`/`resolve_typeof_interpolation` grow dynamically (no 65536 cap); `_elem_expr` builds dynamic; `fr_cname2` no longer uses unnecessary 65536 calloc. Fixed wrong `&(int){sizeof(ptr)}` cap literals (pointer-sized cap) to `256` in parser_stmt slice temp collection; replaced all `&(int){256}` compound-literal collect_expression/try_parse_sole_call_expr cap args in `parser_stmt.c`/`parser_expr.c` with real cap vars (tracked/growable). Generated indirect-call dispatch argv/variadic-rv arrays (`_argv[64]`, `__rv[64]`) made dynamic (argc-sized); generated indirect-call capture list (`_caps[8]`, `_ncaps < 8`) made dynamic. Fixed parser_expr `_AL_APP` fixed 4096 scratch/truncation (now dynamic snprintf-sized append). Fixed parser_stmt type-compat numeric-string check fixed `buf[128]` truncation (dynamic). Remaining: continue auditing remaining fixed-size assumptions in generated C patterns and larger compiler-struct limits (token/AST/obj field/fixed capacities) where they still exist.

## Status summary (current)

### Resolved (confirmed in code)
- **Token/AST/scope/lexer/errors are dynamic:** `Token.value` and `ASTNode.name/value` are heap-owned `char*`; lexer token array grows dynamically; `Scope.vars` and `Scope.funcs` are growable; `ErrorState` errors/messages/source lines are dynamic.
- **E1 (done):** fixed compiler-side mangled-name/error-message truncation spots removed (`_en` dynamic, generated strict `toint/tofloat` error messages dynamic via `_ltng_ds_fmt`, interpolated string/identifier chunks dynamic). `_AL_APP` 4096 fixed scratch/truncation replaced with dynamic snprintf-sized append.
- **E2 (done):** generated runtime frame-depth stacks (locals/arena/cap/at) are growable (no fixed 256 frame arrays).
- **E3 (done/practical):** removed 65536 min-floor patterns in compiler helpers; `BUF_SET` no floor; `SNPRINTF_FULL` is cap-aware `(buf,cap,...)`, updates cap on every write, and has no 256 floor (shared STMT_APPEND buffers pass real caps; non-shared use compound-literal caps). All `&(int){256}` collect-expression/sole-call cap literals removed from `parser_stmt.c`/`parser_expr.c`. `append_resolved_text`/`resolve_typeof_interpolation` grow dynamically; `_elem_expr` builds dynamically; `fr_cname2` no unnecessary 65536 calloc.
- **Generated-runtime fixed-size limits removed:** indirect-call `_argv[64]`/`__rv[64]` dynamic (argc-sized); indirect-call capture unpacking `_caps[8]`/`_ncaps < 8` dynamic; strict toint/tofloat error buffer dynamic; truthy parsing buffer dynamic.
- **Parser fixed name/field scratch removed where found:** fixed field/method-name char[128] scratch replaced by token-pointer refs; numeric-string compatibility check `buf[128]` made dynamic.

### Remaining (real, but small/semantic or non-user-data)
- `codegen.c` generated `_ltng_strict_tochar`: `tmp[2]` (single-char buffer by definition; not a truncation limit).
- Counter/temp-name `snprintf` buffers sized for int IDs (e.g. `_tn[64]`, `_tmpn[64]`, `_cmn[64]`) — bounded by integer text width, not user-controlled data.
- `parser_expr.c` `l5[6]` boolean-literal normalize for the literal token `"false"` check (semantic fixed size, not user-data truncation).
- Generated throw formatting `char _ltng_tm[64]` for int/float-to-string in throw-value path (sufficient for `%lld`/`%g`; low-risk).

### Not limits (growable initial capacities / by design)
- Many `256/4096/64` values in compiler source are **initial** capacities for buffers that grow (e.g. malloc(256)+cap vars, vcap doubling, lexer token/string buffers that realloc, compiler_err buffer realloc path). These are not fixed limits.

### Audit note
- This list was refreshed by scanning `source_code/compiler/source/src/*` for fixed `char foo[N]` arrays and fixed-cap patterns. The major user-data truncation/static-capacity limits identified in E1-E3 are resolved; remaining items above are small semantic/counter buffers or growable initial sizes.
