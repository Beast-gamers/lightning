# Lightning Memory Leak / Safety Test Guide

Comprehensive memory-leak and memory-safety checks for the Lightning compiler/runtime (`.ltng` -> generated C). Run these after runtime/codegen/ownership changes (see `PRIORITY.md`).

## Tools

| Tool | Purpose | Status in this proot env |
|---|---|---|
| **Valgrind (Memcheck)** | Leak detection, invalid reads/writes/frees, use-after-free | **Works** (installed: `/usr/bin/valgrind`) |
| **clang ASan (AddressSanitizer)** | Buffer overflow, UAF, double-free, leaks (ASan/LSan runtime) | **Works** (preferred ASan in this env; `clang` + `llvm-symbolizer` installed) |
| **gcc ASan** | Same class as ASan | **Broken in this proot** (shadow-memory mmap startup failure) |
| **UBSan (UndefinedBehaviorSanitizer)** | Undefined behavior (signed overflow, bad shifts, misaligned/invalid UB cases) | **Works** (gcc/clang `-fsanitize=undefined`) |
| **gcc/clang warnings build** | Compile-time safety/diagnostics | **Required** (`-Wall -Wextra -pedantic -std=c99`, 0 warnings) |
| **Full native test suite** | Functional regression gate | **Required** (`PASS=257 FAIL=0 SKIP=0` expected on current baseline) |

## 0) Build (warning-clean)

```sh
cd /main/language/source_code/compiler
make clean && make -j4
# or dev warning check:
# (project build should remain warning-clean under -Wall -Wextra -pedantic -std=c99)
```

## 1) Full regression suite (must pass before commit)

```sh
cd /main/language
LTNG=/tmp/opencode/ltng_test bash development/tests/run_tests.sh
# or direct:
bash development/tests/run_tests.sh
```

Expected: `PASS=... FAIL=0 SKIP=0`.

## 2) Valgrind (primary leak check)

Valgrind is the primary leak/UAF check in this environment.

### Single test (emit C, compile with debug, run under valgrind)

```sh
cd /main/language
LTNG_BOLT=1 /tmp/opencode/ltng_test --emit-c development/code/array_test.ltng /tmp/array_test.c
gcc -w -g -O0 -o /tmp/array_test_vg /tmp/array_test.c -lm
valgrind --tool=memcheck \
  --leak-check=full \
  --show-leak-kinds=definite,indirect \
  --errors-for-leak-kinds=definite,indirect \
  --undef-value-errors=no \
  --error-exitcode=99 \
  /tmp/array_test_vg
```

Pass criteria:
- `ERROR SUMMARY: 0 errors from 0 contexts`
- `definitely lost: 0 bytes`, `indirectly lost: 0 bytes`

### Representative memory-sensitive targets

Run the same Valgrind command on generated binaries for:

```text
development/code/array_test.ltng
development/tests/runtime/phase5_obj_field_array_obj.ltng
development/tests/runtime/phase5_arrays_objects_jagged.ltng
development/tests/runtime/phase5_objh_udm_array_stmt.ltng
development/tests/runtime/phase4_propagation.ltng
development/tests/runtime/phase5_try_finally*.ltng / exception tests
development/tests/runtime/phase5_nested_objects*.ltng
```

Also include any new test added for the change.

## 3) clang ASan (AddressSanitizer) — proot-compatible ASan

Use **clang ASan** in this proot (gcc ASan is broken here).

```sh
cd /main/language
LTNG_BOLT=1 /tmp/opencode/ltng_test --emit-c development/code/array_test.ltng /tmp/array_test.c
clang -fsanitize=address -g -fno-omit-frame-pointer -O1 -o /tmp/array_test_asan /tmp/array_test.c -lm
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:symbolize=1 \
  /tmp/array_test_asan
```

Pass criteria:
- program exits normally with expected output
- no ASan error report (no heap-use-after-free, heap-buffer-overflow, double-free, leaks)

Notes:
- If symbolization is missing, ensure `llvm-symbolizer` is on PATH (it is installed in this env).
- `gcc -fsanitize=address` is known to fail in this proot (shadow-memory mmap); do not treat that as a Lightning regression.

## 4) UBSan (UndefinedBehaviorSanitizer)

```sh
cd /main/language
LTNG_BOLT=1 /tmp/opencode/ltng_test --emit-c development/code/array_test.ltng /tmp/array_test.c
clang -fsanitize=undefined -g -fno-omit-frame-pointer -O1 -o /tmp/array_test_ubsan /tmp/array_test.c -lm
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  /tmp/array_test_ubsan
```

Alternative (gcc UBSan):

```sh
gcc -fsanitize=undefined -g -fno-omit-frame-pointer -O1 -o /tmp/array_test_ubsan_gcc /tmp/array_test.c -lm
```

Pass criteria:
- no UBSan diagnostics

## 5) Quick smoke (manual)

```sh
cd /main/language
cp source_code/builds/bin/ltng /tmp/opencode/ltng_test && chmod +x /tmp/opencode/ltng_test
LTNG_BOLT=1 /tmp/opencode/ltng_test development/code/array_test.ltng /tmp/arr && /tmp/arr >/dev/null && echo OK
LTNG_BOLT=1 /tmp/opencode/ltng_test development/tests/runtime/phase5_obj_field_array_obj.ltng /tmp/obj && /tmp/obj
```

## 6) What to inspect when a leak/error is reported

- **Definite/indirect leaks:** missing release/free on ownership path (arrays/objh/ah, ds strings, arena/locals, exception paths).
- **Invalid free / double free:** retain/release imbalance, stale handle token, missing liveness/magic check, cleanup ordering bug.
- **Use-after-free:** pointer used after arena/locals/frame restore, handle released but still referenced, post-free pointer comparison.
- **ASan/Valgrind stack warnings after longjmp:** confirm whether it is heap-related; only heap/ownership errors count as memory regressions (stack-pointer tracking artifacts may appear in some proot/valgrind cases).

## 7) Suggested "comprehensive" run sequence

1. `make -j4` (warning-clean)
2. `bash development/tests/run_tests.sh` (full suite green)
3. Valgrind on representative array/object/exception tests
4. clang ASan on the same representative tests
5. UBSan on the same representative tests
6. Re-run full suite before commit if code changed

## Environment note

This project runs in a proot/container environment. gcc ASan is not usable here, but **clang ASan + Valgrind + UBSan** provide practical memory-safety coverage. Exhaustive sanitizer/fuzz/long-run CI proof is still tracked separately (Tier 4 item 20).
