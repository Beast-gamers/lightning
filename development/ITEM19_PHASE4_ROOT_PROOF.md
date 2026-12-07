# Item 19 / Phase 4 Root-Safety Proof Artifact

Status: **audit-based proof artifact + machine-checked model proof (Z3)**. GC default is now **conservative mode 1** (`LTNG_GC` unset/`1` = reclaim unmarked rc==0; `0`/`off`/`false` = rollback off; `force` = reclaim unmarked/cycle stress). Default-on was enabled as a controlled decision with rollback.

The Z3 proof is a **theorem-prover-checked proof of a formal model/abstraction** of the runtime invariants (not a proof of the full generated C implementation). The model-to-code link is covered by the audit and machine-checked invariant harness.

## Scope

This artifact covers the Lightning runtime GC root/collection safety model as implemented in generated C from `source_code/compiler/source/src/codegen.c` (Phase 1-4). It is intended to justify why opt-in GC is safe for the audited paths, and to make remaining default-on risk explicit.

## Invariants

1. **Single GC safe point.** `_ltng_gc_collect()` is emitted only at `codegen_statement` entry (`codegen_statement` emits `_ltng_arena_reset();` then `_ltng_gc_collect();`). No other call site exists in codegen.
2. **No collection inside expressions/mid-statement C blocks.** Because GC runs only at statement entry, C locals/temporaries used inside a single emitted statement/expression cannot be collected while that statement is being evaluated.
3. **Managed heap objects are headered and live-listed.** `_ltng_ah` and `_ltng_objh` embed `LtngHeapObj` header (`magic/kind/mark/flags/rc/next`) and are linked in `_ltng_heap_live`.
4. **Mark roots are explicit.** `_ltng_gc_mark_roots()` marks:
   - root slots (`_ltng_roots`, kind 1 = char* slot, kind 2 = ah slot)
   - locals table (`_ltng_locals`)
   - arena entries (`_ltng_arena`) including retbuf/arena ds values
   - at-tracked array handles (`_ltng_at`)
   - exception globals (`_ltng_exc_type/msg/value/trace/func/extra`)
   - object-return staging globals (`__ltng_oret_*`) via `_ltng_gc_mark_orets()`
5. **Traversal is conservative for managed handles.** Marking follows `__ltng_ah:` and `__ltng_objh:` tokens and recurses through array/object contained values.
6. **Sweep is non-cascading by element ownership graph.** GC sweep unlinks/reclaims unmarked objects without cascading elem-release through potentially-cyclic containers; cleanup path remains separate.

## Audited root-completeness cases

- User string slots: tracked via `_ltng_locals_track_slot` / `ds_set` / roots.
- User array handles: tracked via `_ltng_at_track` (and root slot kind ah).
- Try/catch/finally: saves/restores roots/at/locals/arena/cap frames; cleanup unwind emits blocks through normal statement emission.
- Loops: per-iteration roots/at reset; for-each/jagged uses separate iteration frame.
- Object-return staging globals: marked (`__ltng_oret_*`).
- Array-return temp in cleanup path: `_ltng_rv` rooted as kind-ah before `emit_cleanup_unwind()` (`fix(runtime): root array return temp during finally unwind`).
- Block-local emitted temps (`__oh/__nah/__ah/__wo/__apv/__rr` etc.): safe under invariant (1)/(2) because no safe point occurs inside emitted statement.

## Machine-checked model proof (Z3)

Toolchain: Z3 4.13.3 (installed in this proot env).

Artifacts:
- `development/proofs/gc_safety.smt2` — SMT2 model of GC safe-point/root/sweep invariants.
- `development/proofs/check_gc_safety.sh` — runs Z3 and checks expected proof results.

Proved properties (Z3 `unsat` for negation): 
- P1: GC never runs during expression evaluation (single safe-point boundary).
- P2: root-class object is not swept.
- P3: reachable object is not swept.
- P4: sweep implies unmarked + collectible condition.
- P5: non-force mode never sweeps rc>0 unmarked object.
- Sanity: model is satisfiable (`sat`).

Run:
```bash
bash development/proofs/check_gc_safety.sh
```

## Evidence

- Build clean: `-Wall -Wextra -pedantic -std=c99`.
- Full suite: `PASS=258 FAIL=0 SKIP=0`.
- `LTNG_MEM_DEBUG=2` mark-walk audit: unreachable_ah=0 unreachable_objh=0 (representative/runtime audit).
- Valgrind smoke: no leaks / 0 errors.
- ASan+leak smoke/soak: plain + `LTNG_GC=1` + `LTNG_GC=force` pass (including copy/slice/push/for-in/cycle/string churn; runtime stress case).
- Full runtime suite under `LTNG_GC=force`: `TOTAL=88 PASS=87 FAIL=1` (only known `phase4_propagation` path-format diff).
- Deterministic stress harness: `development/tests/gc_stress_harness.sh`.
- Deterministic seeded fuzz harness (machine-checked output equivalence across plain/GC=1/GC=force, optional ASan): `development/tests/gc_fuzz_harness.py`.
- Source/generated-C invariant checker (machine-checked): `development/tests/gc_invariant_check.sh`.

## Residual risk (why default is not flipped)

- This is not a machine-checked proof; it relies on codegen invariants.
- Future codegen changes may add managed globals/slots or cross-statement temporaries without root registration.
- No fuzz/long-run CI infrastructure in this environment; harness is deterministic/bounded.
- Proot env has known static-link stall behavior in full suite runs (intermittent), so long-run automation is limited.

## Controlled gate (conscious choice)

- Default is **on (conservative mode 1)**: reclaim only unmarked `rc==0` objects at statement-boundary safe points.
- Rollback: `LTNG_GC=0` (or `off`/`false`).
- Stress/cycle mode: `LTNG_GC=force`.
- Remaining: broader long-run fuzz outside proot limits / CI gate for continued confidence.
