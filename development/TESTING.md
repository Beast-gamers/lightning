# Lightning Testing Guide

## Overview

Reproducible testing infrastructure for the Lightning compiler/interpreter/runtime.

- Compiler/interpreter source: `source_code/compiler/source/src/*`
- Compiler build (native): `cd source_code/compiler && make clean && make -j4` (produces `source_code/builds/bin/ltng`)
- Full multi-arch build/sync: `bash source_code/builds/build.sh`
- Main test runners (run from repo root): `development/tests/` and `development/tests2/`

## Runners (reproducible)

Run from `/main/language` (repo root). Runners create temp artifacts under `/tmp/opencode/*` and print a time summary.

### Suite 1 (main suite)
- Native compile+execute: `bash development/tests/run_tests.sh`
- Interpreter (`--run`, no .c/temp exe): `bash development/tests/run_tests_interp.sh`

### Suite 2
- Native compile+execute: `bash development/tests2/run_tests.sh`
- Interpreter (`--run`, no .c/temp exe): `bash development/tests2/run_tests_interp.sh`

### All suites
- `bash development/tests/run_all_suites.sh`

### Useful env vars
- `LTNG=/path/to/ltng` — use a specific compiler binary
- `LTNG_REBUILD=0` — skip rebuild/copy in runners (use existing `LTNG`)
- `LTNG_CC=...` — override C compiler used by `ltng` native compilation
- `LTNG_BOLT=1` — required for direct `ltng` invocation (bolt/runner sets this)

## What the runners do

`run_tests.sh` / `run_tests_interp.sh`:
1. Build/copy compiler (unless `LTNG_REBUILD=0`).
2. Run positive cases by compiling+executing native binaries (or `ltng --run` for interp runner).
3. Compare stdout to `.expected` when present.
4. Enforce `.exitcode` and `.stderr` expectations when present.
5. Run negative/check cases (`--check` expected pass/fail as appropriate).
6. Report `PASS/FAIL/SKIP` (+ `FALLBACKS` for interp runner) and exit non-zero on failure.

Interp runner also fails on interpreter fallbacks (`FALLBACK:` in log) to prevent silent C-compiler fallback.

## Test categories

Under `development/tests/`:
- `lexer/` — lexer/tokenization cases.
- `parser/` — parse/syntax acceptance/rejection.
- `semantic/` — semantic/front-end validation (`--check`).
- `runtime/` — runtime behavior (native and/or interp), with `.expected`.
- `codegen/` — codegen/emit checks.
- `e2e/` — end-to-end source-to-executable scenarios.
- `native/` — native executable behavior/CLI/exit behavior.
- `regression/` — permanent regressions.
- `adversarial/` — malformed/boundary/interaction stress cases.

`development/tests2/` contains additional expanded cases (same conventions).

## Adding tests

- Prefer small, focused tests named by feature/behavior.
- For deterministic stdout, add `<name>.expected`.
- For expected exit code, add `<name>.exitcode`.
- For deterministic stderr, add `<name>.stderr` (runner normalizes paths/basenames as needed).
- For negative tests, ensure non-zero compiler exit and document intent in comments.
- For every bug fix, add a regression test (see bug-fixing protocol).
- Native validation requires executing the produced binary (not just compile/check/emit).

## Native executable / CLI validation

A native test is only valid when the produced executable is run. Verify exit codes and stderr when relevant.

## Memory/safety checks (when available)

Tools vary by environment; record results when run.
- UBSan script: `bash development/tests/run_ubsan.sh`
- Sanitizer/memory scripts (when supported): `development/tests/run_asan.sh`, `development/tests/memory_validation.sh`, `development/tests/gc_stress_harness.sh`, `development/tests/gc_invariant_check.sh`
- Valgrind/proofs when installed: `development/proofs/*`

Note: ASan may be unavailable in some container/proot environments; UBSan is a lighter fallback.

## Baseline (latest verified this session)

- Suite 1 native: `PASS=274 FAIL=0 SKIP=0`
- Suite 1 interp: `PASS=274 FAIL=0 SKIP=0 FALLBACKS=0`
- Suite 2 native: `PASS=360 FAIL=0 SKIP=0`
- Suite 2 interp: `PASS=360 FAIL=0 SKIP=0 FALLBACKS=0`

(Counts change as suites evolve; rerun runners for current totals.)

## Reproducibility notes

- Run from repo root.
- Keep temp artifacts under `/tmp/opencode/*`.
- Do not depend on network/external services for core tests.
- Preserve existing tests/expected outputs; update only for intentional, verified behavior changes.
