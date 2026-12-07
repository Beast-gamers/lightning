; Item 19 Phase 4 GC safety model (Z3)
; Machine-checked model/proof obligations. This models the runtime invariants,
; not the full C implementation. Unsat results mean the negated property has no
; counterexample within this model.

(set-logic ALL)

; --- domains / state ---
(declare-sort Obj 0)
(declare-sort Slot 0)

(declare-const gc_runs Bool)
(declare-const at_statement_boundary Bool)
(declare-const in_expression Bool)
(declare-const mode_force Bool)

(declare-fun marked (Obj) Bool)
(declare-fun reachable_from_roots (Obj) Bool)
(declare-fun live (Obj) Bool)
(declare-fun rc_zero (Obj) Bool)
(declare-fun in_locals (Obj) Bool)
(declare-fun in_arena (Obj) Bool)
(declare-fun in_at (Obj) Bool)
(declare-fun in_root_slots (Obj) Bool)
(declare-fun in_exc_globals (Obj) Bool)
(declare-fun in_oret_globals (Obj) Bool)
(declare-fun swept (Obj) Bool)

; --- invariant axioms (modeling codegen/runtime design) ---

; I1: single safe point - GC runs only at statement boundary.
(assert (= gc_runs at_statement_boundary))

; I2: statement boundary and in-expression are mutually exclusive in this model.
(assert (not (and at_statement_boundary in_expression)))

; I3: root marking covers all root classes.
(assert (forall ((o Obj))
  (=> (or (in_locals o) (in_arena o) (in_at o) (in_root_slots o) (in_exc_globals o) (in_oret_globals o))
      (marked o))))

; I4: reachable objects are marked by mark phase (abstraction of graph traversal).
(assert (forall ((o Obj)) (=> (reachable_from_roots o) (marked o))))

; I5: root-class membership implies reachable from roots.
(assert (forall ((o Obj))
  (=> (or (in_locals o) (in_arena o) (in_at o) (in_root_slots o) (in_exc_globals o) (in_oret_globals o))
      (reachable_from_roots o))))

; I6: sweep condition.
(assert (forall ((o Obj))
  (= (swept o)
     (and gc_runs (live o) (not (marked o)) (or mode_force (rc_zero o))))))

; --- Proof obligation P1: GC never runs during expression evaluation. ---
(push)
(assert (not (=> gc_runs (not in_expression))))
(check-sat) ; expect unsat
(pop)

; --- Proof obligation P2: any root-class object is not swept. ---
(push)
(declare-const o Obj)
(assert (or (in_locals o) (in_arena o) (in_at o) (in_root_slots o) (in_exc_globals o) (in_oret_globals o)))
(assert (live o))
(assert gc_runs)
(assert (swept o))
(check-sat) ; expect unsat
(pop)

; --- Proof obligation P3: reachable object is not swept. ---
(push)
(declare-const o2 Obj)
(assert (reachable_from_roots o2))
(assert (live o2))
(assert gc_runs)
(assert (swept o2))
(check-sat) ; expect unsat
(pop)

; --- Proof obligation P4: swept implies unmarked and collectible condition. ---
(push)
(declare-const o3 Obj)
(assert (swept o3))
(assert (not (and (not (marked o3)) (or mode_force (rc_zero o3)))))
(check-sat) ; expect unsat
(pop)

; --- Proof obligation P5: non-force mode never sweeps rc>0 unmarked object. ---
(push)
(declare-const o4 Obj)
(assert (not mode_force))
(assert (not (rc_zero o4)))
(assert (swept o4))
(check-sat) ; expect unsat
(pop)

; --- Sanity: model is satisfiable (not vacuous). ---
(push)
(declare-const o5 Obj)
(assert (live o5))
(assert (in_locals o5))
(assert at_statement_boundary)
(check-sat) ; expect sat
(pop)
