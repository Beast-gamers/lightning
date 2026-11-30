# Remaining Limitations Plan (Easiest → Hardest)

## Tier 1 — Easy (localized tests/docs/small guards) — DONE
1. [x] **Conversion edge-case coverage gaps** - Add more runtime/compile-time tests for remaining permutations (nested conversions, unusual contexts, `tobool`/`tochar` edge inputs) and tighten docs; low risk, mostly tests.
2. [x] **Div/mod unusual emitted-form coverage** - Add targeted tests/fixes for any remaining weird emitted-expression shapes (beyond already-covered compound/complex subexpressions); small codegen/parser guards if found.
3. [x] **Typed-catch ergonomics/docs edge cases** - Small improvements around exact-match behavior documentation/tests (e.g., whitespace/type name edge cases, catch-all ordering expectations); no semantics redesign.
4. [x] **Diagnostic wording improvements (targeted)** - Improve specific confusing messages (parse/catch/conversion/type mismatch) without redesigning diagnostics system.
5. [x] **Limitations/PHASE_STATUS drift cleanup** - Keep counts/caveats precise as tests change; trivial but important.

## Tier 2 — Medium (contained compiler/codegen work) — IN PROGRESS
6. [x] **More provable type-compatibility checks** - Extend conservative compile-time rejection for obvious mismatches in more contexts, while preserving dynamic pass-through behavior.
7. [x] **Return-type/path validation hardening** - Cover more provable annotated-return mismatch/control-flow cases; avoid false positives in dynamic code.
8. [x] **Sole-call typing inference gaps (partial)** - Covered paths infer through annotated/prescanned/analyzed returns; remaining conservative string fallback is limited to truly unknown/mixed forward-unparsed cases and is tracked under Tier 3 typing/heuristics work.
9. [x] **Copy/slice general expression-context gaps (partial)** - Supported in let/set, for-in, write/args, return array literals, return arr.copy()/slice(), and .length/method scalar chains; remaining free-standing array-temp value use is constrained by Tier 3 first-class array-value model.
10. [x] **Base-param UDM array-receiver detection gaps (partial)** - Pre-scan detects array methods/indexing/for-in and `base.method(...)` for base params; remaining plain-value patterns are intentionally conservative to avoid mis-typing string base-param UDMs.
11. [x] **Exception model ergonomics** - e.g., better catch-type matching utilities/patterns or clearer runtime error typing; still without inheritance/user-defined exception classes.

## Tier 3 — Hard (cross-cutting semantics/runtime)
12. **`+` add/concat ambiguity** - **Addressed.** `+` is deterministic: definite string literal/helper or any typed string/char operand => string concatenation; all-plain typed string/char vars => concatenation; remaining dynamic/unknown cases fall back to runtime `_ltng_add_sn`. Unknown for-in array element types are kept dynamic to preserve runtime numeric-add behavior in accumulation patterns.
13. **Heuristic typing/coercion cleanup** - **Addressed (practical scope).** Tightened runtime numeric-string heuristics (`_ltng_is_num_str` rejects malformed multi-dot strings), made mixed `+` deterministic via string-wins typed rules, and kept unknown for-in element types dynamic for safe runtime behavior. Remaining edge-case heuristics should be reported as bugs with concrete repros.
14. **Arrays not fully first-class / expression-value limits** - **Done (practical Tier 3 scope) + Native array model Phase 5 complete.** Array literals/call-returned arrays/array-chain temps supported in practical expression/value contexts (args, write, let/const/set, return, for-in, postfix chains, string concat). Statically-known array params/returns now use native `_ltng_ah*` ABI; direct calls box/unbox at char* boundaries; indirect dispatcher adapts. Named mutable locals remain `data/len/cap` with boundary conversions. Dynamic/generic char* boundaries still use tagged boxed handles; unusual low-level shapes should be reported as bugs.
15. **Exception object model depth** - **Partially addressed.** Catch vars expose type/message/trace/stack/line/column/function/value fields; `throw e` for an exception-like object preserves type/message/value/line/column/function/trace. First-class exception instances, custom fields/classes/inheritance remain.
16. **Runtime/compile-time memory audit & ownership strategy** - **Partially addressed.** Fixed obvious compiler-side leaks in main utility paths (copy/run/log buffers) and continuing targeted audit; comprehensive ownership/lifetime model and leak/audit coverage across compiler+generated runtime remain.
17. **Rotating/static return-buffer aliasing/lifetime constraints** - **Partially addressed (architectural progress).** Replaced major rotating temp-string rings with a frame-aware arena (`_ltng_arena_*`) in generated runtime: statement/loop resets, function/main frame push/pop, try/catch arena save/restore, and arena cleanup. Migrated concat/repeat/add_sn/ad/as/from_int/from_double/strict_tochar/ptr_to_str/ah_box/arr_pop/arr_pop_index/retbuf/retbuf_fmt. Remaining: comprehensive ownership/lifetime audit for ds_new locals/retval and exception/longjmp paths, and any remaining aliasing hazards outside migrated helpers.

## Tier 4 — Very hard / architectural / env-limited
18. **Arrays of objects / jagged dynamic arrays (first-class)** - Requires major runtime collection/value-model redesign.
19. **Unified automatic memory management / GC-like cleanup** - Large runtime + codegen redesign with compatibility/perf risks.
20. **Full memory/tooling validation** - Valgrind unavailable and ASAN unusable in this proot/container env; comprehensive sanitizer/leak-stress/fuzz proof needs compatible environment/CI.
