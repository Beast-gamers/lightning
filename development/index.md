# Development Index

Index of documentation/planning files and their purpose.

## Root-level planning/notes
- `PRIORITY.md` — Priority list / focus items for work.
- `add_num.md` — Notes/plan for adding/improving `num` type behavior.
- `array_plan.md` — Plan for array semantics/implementation work.
- `interpreter.md` — Interpreter design/behavior notes.
- `interpreter_fallback_plan.md` — Plan for interpreter `--run` fallback elimination/fixes.
- `interpreter_fallback_finish_plan.md` — Completion/status plan/results for remaining interpreter fallback cases.
- `limitation_plan.md` — Plan for addressing language/compiler limitations.
- `memory_test.md` — Memory testing notes/results.

## Development docs (`development/`)
- `development/index.md` — This index (file map and purpose).
- `development/promt.md` — Main project prompt/spec: phased roadmap, rules, acceptance criteria.
- `development/OBJECT_SYSTEM_AUDIT_PLAN.md` — Object-system audit findings and phased fix plan (`set x.a = 5` only; no `to` form).
- `development/OBJECT_SYSTEM_BUGS.md` — Current object-system bug/risk/gap audit with repros and fix priority.
- `development/PHASE_STATUS.md` — Phase-by-phase implementation/verification status log.
- `development/PHASE1_PLAN.md` — Detailed Phase 1 (type system) plan and step tracking.
- `development/CHANGELOG.md` — Chronological record of implemented changes/fixes/tests.
- `development/TESTING.md` — How to run tests, test layout/conventions, verification notes.
- `development/DEVELOPMENT_AUDIT.md` — Initial repository/compiler/runtime audit and baseline findings.
- `development/AUDIT_REPORT.md` — Audit report/findings summary.
- `development/documentation.md` — Language/compiler user-facing documentation (syntax/features/behavior).
- `development/limitations.md` — Known limitations/gaps and behavior caveats.
- `development/DYNAMIC_LIMITS.md` — Notes on dynamic-limit work/status.
- `development/STATIC_LIMITS_AUDIT.md` — Audit of static/fixed limits in compiler/runtime.
- `development/boxed_value_plan.md` — Plan for boxed/runtime value model changes.
- `development/ITEM19_MEMORY_ARCHITECTURE_PLAN.md` — Memory architecture plan (item 19).
- `development/ITEM19_PHASE4_ROOT_PROOF.md` — Root-cause/proof notes for item 19 phase 4.
- `development/value` — Scratch/value-model notes (non-markdown).

## Test directories
- `development/tests/` — Main automated test suite (runners + lexer/parser/semantic/runtime/codegen/e2e/native/regression/adversarial cases).
- `development/tests2/` — Second/expanded test suite.
- `development/proofs/` — Proof/validation scripts/checks.
- `development/examples/` — Example programs.
- `development/code/` — Development/corpus code samples used during implementation.

## Build/source (reference)
- `source_code/compiler/` — Compiler/interpreter source (`source/src/*.c`).
- `source_code/builds/` — Build scripts, packaged binaries, platform wrappers/installers.

- `OBJECT_SYSTEM_FIX_PLAN.md`: detailed implementation plan for remaining object bugs/gaps (desync, computed keys, parity, semantics).
