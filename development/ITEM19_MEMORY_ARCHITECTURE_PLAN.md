# Item 19 — Unified Automatic Memory Management / GC-like Cleanup Plan

## Goal

Eliminate manual memory-balancing burden and remaining leak/double-free/cycle classes in the Lightning runtime/codegen by moving to a **single, explicit ownership model with accurate roots and optional cycle collection**.

This is an architecture/redesign plan (not an immediate risky sweep). It respects `PRIORITY.md`:

- No static limits (no fixed-size root/handle tables as a "fix"; all registries dynamic).
- No workarounds (fix root causes; no silent fallback to unsafe behavior).
- No compiler warnings (`-Wall -Wextra -pedantic -std=c99` => 0 warnings).
- Keep tests green; run full native suite before commits.
- Run Valgrind (and clang ASan/UBSan in this proot) for memory-sensitive changes.

## Current State (as of 2026-12-05)

### What exists

- **Refcounted heap handles**
  - `_ltng_ah` (array handle): `d/len/cap/rc/magic`, live registry (`_ltng_ah_live*`), liveness checks in retain/release/unbox.
  - `_ltng_objh` (object handle): `k/v/n/cap/rc/magic`, live registry (`_ltng_objh_live*`), liveness checks in retain/release/unbox.
- **Unified helpers (partial)**
  - `_ltng_handle_retain(const char *s)` retains ah/objh token.
  - `_ltng_elem_release(char *s)` releases ah/objh token payload.
  - `_ltng_elem_dup_retain()` used by array store/copy/slice/insert paths.
  - `_ltng_ds_set` / `_ltng_ds_slot_set` use unified retain path.
- **Dynamic string / frame tracking**
  - Locals registry (`_ltng_locals*`, frames) with dedupe tracking and cleanup.
  - Arena registry (`_ltng_arena*`, frames) for temporaries.
  - Array-handle slot tracking (`_ltng_at*`) for native `_ltng_ah*` slots.
  - Capture box tracking (`_ltng_cap_*`) with cleanup.
- **Cleanup paths**
  - Frame pop/restore for locals/arena/at/cap.
  - Exit/uncaught cleanup: cap/locals/at/arena cleanup then `_ltng_handles_cleanup()`.
  - `_ltng_handles_cleanup()` force-releases remaining live ah/objh handles at process end (safety net).
- **Ownership semantics**
  - Array element storage deep-copies + retains handles (`arr_set_elem/insert/copy/slice` use dup+retain).
  - Object field set (`_ltng_objh_set`) retains handles and releases old values safely.
  - Deepcopy-on-store prevents most container-element refcount cycles.

### Proven/validated

- Full native suite green: `PASS=257 FAIL=0 SKIP=0` (current baseline).
- Valgrind clean on representative array/object/exception cases (no definite/indirect leaks).
- clang ASan works in this proot; gcc ASan fails due proot shadow-memory mmap.

## Remaining Problem (why item 19 is not fully closed)

1. **No true mid-run cycle collection.**
   - Refcounting cannot reclaim cycles.
   - Exit sweep reclaims leftovers only at process end.

2. **No accurate GC root set for tracing/sweeping.**
   - Known roots/registries: locals, arena, at slots, capture boxes, exception globals/saved frames (partially), live handle registries.
   - Missing as explicit GC roots: raw C temporaries/pointers in generated code (`_ltng_ah*`, `_ltng_objh*`, transient `char*` tokens not registered), function-local native values, and compiler-generated temporaries across expression evaluation.
   - A naive mark-sweep that frees "unmarked" objects is unsafe (UAF/double-free).

3. **Ownership is still distributed across codegen patterns.**
   - Runtime helpers are improved, but codegen still emits ownership-sensitive sequences in many places.
   - Duplication increases regression risk.

4. **No cycle-capable long-running reclamation.**
   - Long-running programs may accumulate unreachable cyclic graphs (where cycles are representable) until exit.

## Design Principles

1. **One owner model, one API** for all heap-managed runtime values.
2. **All heap references discoverable** (rooted or child-linked) before any tracing GC is enabled.
3. **Handles/tokens are internal implementation details**, not ad-hoc string conventions scattered through codegen.
4. **Refcount fast path + optional tracing cycle collector** (hybrid) rather than replacing everything at once.
5. **No static limits** in roots, frames, handle lists, or object/array capacities.
6. **Fail-safe cleanup**: exit/uncaught cleanup remains as a backstop during migration.

## Proposed Architecture

### A. Unified Runtime Value Header (internal)

Introduce a common managed-object header (internal runtime only):

```c
typedef enum { LTNG_HEAP_ARR = 1, LTNG_HEAP_OBJ = 2 /* future */ } LtngHeapKind;
typedef struct LtngHeapObj {
    LtngHeapKind kind;
    unsigned int magic;
    unsigned char mark;
    unsigned char pinned;   /* temp/root pin during critical sections */
    int rc;
    struct LtngHeapObj *gc_next; /* intrusive global object list */
} LtngHeapObj;
```

Then embed/header-wrap existing payloads:

- array payload (`_ltng_ah`) becomes/contains `LtngHeapObj hdr;`
- object payload (`_ltng_objh`) becomes/contains `LtngHeapObj hdr;`

Benefits:
- one live list, one mark bit, one retain/release core, one debug/cleanup path.
- no parallel ah/objh lifecycle logic.

Migration note: keep token encoding (`__ltng_ah:...`, `__ltng_objh:...`) initially for compatibility; add kind-specific unbox helpers that validate `hdr.magic` + `hdr.kind`.

### B. Explicit Root Manager (required before tracing)

Add a dynamic root stack API (no fixed size):

```c
void _ltng_root_push(void **slot, LtngRootKind kind);
void _ltng_root_pop_frame(void);
void _ltng_root_push_frame(void);
```

Root categories:
- `ROOT_DS_SLOT` (`char **`) — dynamic string slots (locals/globals/temps that may hold tokens)
- `ROOT_AH_SLOT` (`_ltng_ah **`) — native array slots
- `ROOT_OBJ_SLOT` (`_ltng_objh **`) — native object slots (if/when used)
- `ROOT_TOKEN_SLOT` (`char **`) — temp token holders used during expression evaluation

Codegen rule:
- every mutable slot that can hold a managed reference is either in locals/at/cap/root frames.
- every temporary managed pointer/token created across a call/throw boundary is rooted.

This removes the current "raw temp not a root" blocker.

### C. Rooted Temporary API for Codegen

Add helpers used by emitted C:

```c
char *_ltng_rooted_ds(const char *s);          /* arena/local-rooted ds */
_ltng_ah *_ltng_ah_root(_ltng_ah **slot);       /* registers slot */
void _ltng_token_root_push(char **slot);
void _ltng_token_root_pop_frame(void);
```

And codegen emission rules:
- emit root-frame push/pop around expression statements/complex expressions where temps escape.
- for call arguments that are handle tokens, evaluate into rooted temps before call.
- for native array returns/params, keep `at` tracking but unify under root manager.

### D. Child-Edge Traversal (for GC)

Add one traversal function per managed kind:

```c
void _ltng_gc_visit_value(const char *token);
void _ltng_gc_visit_heapobj(LtngHeapObj *o);
```

Traversal rules:
- array: scan elements; visit tokens (`__ltng_ah:` / `__ltng_objh:`)
- object: scan values; visit tokens
- strings: no child edges (but tokens may encode refs)

No static recursion depth limit: use an explicit dynamic mark stack.

### E. Safe Collector (hybrid)

#### Phase 1 (safe now): precise refcount + exit sweep + diagnostics
- keep refcount as primary.
- keep exit/uncaught sweep.
- add optional debug counters (`LTNG_MEM_DEBUG=1`): live objects, total alloc/free, peak, cleanup-swept count.

#### Phase 2 (after roots are complete): trial-deletion / cycle collector
- use Bacon-Rajan style trial deletion or a simple mark-scan for candidate cycles.
- trigger only at safe points (statement boundaries / allocation thresholds), never mid-expression without root barriers.
- dynamic thresholds (grow/shrink by live count), no fixed limits.

#### Phase 3 (optional): full mark-sweep for cycles
- mark from explicit roots only.
- sweep unmarked objects with rc-cycle awareness.
- only enable when root coverage tests pass.

## Codegen Changes (concrete)

### 1. Centralize ownership emission

Replace ad-hoc emitted retain/release snippets with helper calls:

- `if (_ltng_rv) _ltng_ah_retain(_ltng_rv);` -> `_ltng_ah_retain_if(...)`
- inline token retain/release sequences -> `_ltng_handle_retain/_ltng_elem_release`
- ds slot init/set/assign patterns -> one helper family

### 2. Rooted evaluation for complex expressions

In `parser_expr.c`/`codegen.c` expression emission:
- create temp slot registration when evaluating nested calls/method chains that produce handle tokens.
- ensure temps survive nested calls/throws.
- release/unroot on scope exit.

### 3. Unify frame lifecycle

Single frame object in runtime:
- locals frame
- arena frame
- at frame
- cap frame
- root frame

Expose `_ltng_frame_push()` / `_ltng_frame_pop()` / `_ltng_frame_restore()` to reduce mismatched ordering bugs.

### 4. Exception integration

- ensure exception value/extra/stack/trace strings are registered roots.
- ensure try/catch/finally restore also restores root frame.
- ensure pending throw temps are rooted until handled.

## Migration Plan (phased, test-gated)

### Phase 0 — Baseline & instrumentation (safe)
- add mem-debug counters/stats (off by default).
- add internal assertions in debug builds (`LTNG_MEM_DEBUG=1`) for live-registry invariants.
- document invariants (this file + code comments).

**Gate:** full suite green; Valgrind/clang ASan/UBSan clean on representative cases.

### Phase 1 — Ownership API unification
- route all token retain/release through helpers.
- remove duplicate retain/release code in codegen emission.
- unify ds/objh/arr ownership paths completely.

**Gate:** full suite green; no warning regressions; Valgrind clean.

### Phase 2 — Root manager (no GC yet) — DONE (structural)
- [x] add dynamic root frames/slots.
- [x] codegen emits root push/pop/restore for managed temps/slots (frame push + try/catch/finally restore + pop/cleanup wired).
- [x] register major managed roots: ah slots (`_ltng_at_track`), cap local/box slots, ds slots on `ds_set/ds_slot_set`, ds locals via `locals_track_slot`.
- [x] debug mark/visit scaffolding added (no sweeping/freeing).
- [x] keep refcount + exit sweep as reclamation.

**Gate:** full suite green (`PASS=257 FAIL=0 SKIP=0`); mem-debug smoke clean on representative array/object cases.
- [x] hardening pass: alias retain/release, for/for-each/numeric-for/catch root scoping, removed ds_set auto-root stale-slot source, tracked copy/slice decl temp ah handles.
- [x] `LTNG_MEM_DEBUG=2` mark-walk audit: 54 runtime tests unreachable_ah=0 unreachable_objh=0.
Remaining: continue auditing any newly added codegen temp paths as code evolves.

### Phase 3 — Heap object header unification — DONE (slice 1-2)
- [x] `LtngHeapObj` header (magic/kind/mark/flags/rc/next) embedded in `_ltng_ah` and `_ltng_objh`.
- [x] Unified intrusive live-object list (`_ltng_heap_live`) with per-kind counters for debug.
- [x] Unbox/retain/release/GC sweep/cleanup use shared header + kind-aware dispatch; token API (`__ltng_ah:`/`__ltng_objh:`) unchanged.
- [x] Fixed inline parser_expr emitted rc check to use `hdr.rc`.

**Gate:** build clean; full suite `PASS=257 FAIL=0 SKIP=0`; clang ASan smoke (plain + `LTNG_GC=force`) clean; valgrind smoke no leaks (proot libc-init noise only).

### Phase 4 — Safe-point cycle collector (opt-in first) — DONE
- [x] mark/visit traversal from roots (debug/GC use).
- [x] safe-point collector: `LTNG_GC=1` (unmarked rc==0 reclaim, **default**), `LTNG_GC=force` (unmarked reclaim, cycle mode), `LTNG_GC=0` (rollback/off).
- [x] safe point at statement boundary (`_ltng_gc_collect()` after arena reset); no sweep inside C expressions.
- [x] sweep avoids cascading elem_release (cycle double-free prevention).
- [x] `LTNG_MEM_DEBUG=2` mark-walk audit: 54 runtime tests clean (unreachable_ah=0 unreachable_objh=0).
- [x] clang ASan + GC=force smoke clean on representative cases.
- [x] loop/frame hardening for per-iteration temps (while/do-while/for/for-each, jagged 2-frame); GC counters in mem-debug.
- [x] broader ASan+leak soak (10k copy/slice/push + 2k for-in copy + 2k cycle iterations) passes plain / `LTNG_GC=1` / `LTNG_GC=force`.
- [x] added deterministic runtime stress test `development/tests/runtime/phase5_gc_stress.ltng` (copy/slice/for-in/cycle/string churn; also validated under ASan+`LTNG_GC=force`).
- [x] full runtime suite under `LTNG_GC=force`: `TOTAL=88 PASS=87 FAIL=1` (only known `phase4_propagation` path-format diff).
- [x] control-flow audit: GC only at statement entry; try/catch saves/restores roots+at+locals+arena+cap; no obvious cross-statement unmanaged temp found.
- [x] object-return staging globals (`__ltng_oret_*`) marked as GC roots via emitted `_ltng_gc_mark_orets()`.
- [x] array-return temp (`_ltng_rv`) in try/finally cleanup path tracked as GC root (`_ltng_roots_track`, kind ah) before unwind/finally statements.
- [x] expression-temp audit: GC runs only at `codegen_statement` entry (no mid-expression/mid-statement safe point), so C locals inside one emitted statement cannot be collected mid-statement; managed returns are arena/retbuf-rooted, user slots are ds_set/locals/roots/at tracked, exc/oret globals marked.
- [x] audit-based root-safety proof artifact: `development/ITEM19_PHASE4_ROOT_PROOF.md`.
- [x] Z3 machine-checked model proof (safe-point/root/sweep invariants): `development/proofs/gc_safety.smt2`, `development/proofs/check_gc_safety.sh`.
- [x] deterministic GC stress harness: `development/tests/gc_stress_harness.sh` (plain + `LTNG_GC=1` + `LTNG_GC=force`, ASan when available).
- [x] deterministic seeded fuzz harness (machine-checked mode/output equivalence): `development/tests/gc_fuzz_harness.py` (50+ cases, 3 seeds + ASan cases).
- [x] machine-checked source/generated-C invariant checker: `development/tests/gc_invariant_check.sh` (all 88 runtime generated C files checked).

**Gate:** representative + mark-walk + ASan soak + control-flow/statement-boundary root audit + Z3 model proof + invariant/fuzz harnesses green. Default is conservative mode 1 (`LTNG_GC=0` rollback, `LTNG_GC=force` stress).

### Phase 5 — Default-on hardening — DONE (proot-gated)
- [x] enable conservative safe collector mode by default (`LTNG_GC=1`; unmarked rc==0 only). `LTNG_GC=0` rollback, `LTNG_GC=force` stress.
- [x] keep exit sweep backstop (`_ltng_handles_cleanup` / `_ltng_at_cleanup` / `_ltng_arena_cleanup`).
- [x] expand stress/fuzz tests; run Valgrind/ASan gates (harnesses + manual gates in proot).
- [x] proot evidence complete; external long-run fuzz/CI remains an environment follow-up (not a code blocker in this repo).

**Gate:** no regressions; stress tests pass; memory reports stable. Full suite `PASS=258 FAIL=0 SKIP=0` with default GC mode 1.

## Test & Validation Plan

### Required before every commit
- build clean (`-Wall -Wextra -pedantic -std=c99`, 0 warnings)
- `bash development/tests/run_tests.sh` (full suite)

### Memory-sensitive checks (required for item 19 work)
- Valgrind (memcheck) on representative + new tests
- clang ASan on representative + new tests (proot-compatible)
- UBSan on representative + new tests

### New tests to add during redesign

1. **Ownership balance tests**
   - repeated set/overwrite of object fields with ah/objh tokens
   - array copy/slice/insert/pop/clear in loops
   - nested arrays/objects returned through functions

2. **Exception/restore ownership tests**
   - throw/catch across frames holding arrays/objects/captured vars
   - rethrow/nested try/finally with handle-token temps

3. **Root-safety stress tests**
   - nested calls with temporary object/array values
   - method chains on array elements / object fields
   - UDM calls in expression and statement contexts

4. **Cycle tests (when representable)**
   - self-reference/object graph cycle fixtures (or runtime-level synthetic tests)
   - long-running loop creating cyclic garbage; assert stable memory under debug counters / ASan

5. **Long-run leak stress**
   - millions of alloc/free churn (arrays/objects/strings) with no growth trend

## Risks and Controls

- **Risk:** freeing reachable temps during sweep.
  - **Control:** no sweep before root manager complete; safe-point only; debug assertions.

- **Risk:** refcount leaks on early-return/OOM paths.
  - **Control:** central helpers, allocate-before-retain patterns, tests.

- **Risk:** perf regressions from root tracking.
  - **Control:** frame-based root stacks, opt-in debug counters, benchmark hot array/object cases.

- **Risk:** codegen complexity.
  - **Control:** phase rollout, one-file-at-a-time, helper APIs, full-suite gate.

## Acceptance Criteria (Item 19 complete)

- [ ] Single unified runtime ownership model for managed heap objects (ah/objh/other managed handles).
- [ ] Accurate root tracking for all managed references across codegen/runtime boundaries.
- [ ] No manual balancing required in generated/runtime code paths (helpers enforce invariants).
- [ ] Mid-run cycle reclamation works (or cycles proven non-representable + enforced by design/tests).
- [ ] Valgrind/clang ASan/UBSan clean on representative + stress suites.
- [ ] Full native suite green.
- [ ] `limitation_plan.md` and `development/DYNAMIC_LIMITS.md` updated with evidence.

## Immediate Next Step (recommended)

Start **Phase 0/1** only:
- add mem-debug counters (off by default) and unify remaining retain/release emission sites,
- do not enable any mark-sweep until root manager exists.
