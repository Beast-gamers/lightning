# PRIORITY (Strict)

These rules are highest priority for all future work in this repository.

1. **No static limits.**
   - Never introduce fixed-size limits for user data, compiler data, runtime data, buffers, capacities, counts, or generated code.
   - Use growable/dynamic allocation and dynamic tracking.
   - Do not "solve" a limit by raising a constant (e.g. 256 -> 4096/65536). That is still a static limit.

2. **No workarounds.**
   - Fix root causes, not symptoms.
   - Do not add temporary hacks, silent truncation, hidden caps, fallback behavior that masks bugs, or "good enough" shortcuts.
   - If a proper fix is risky, do the safe structured refactor — not a workaround.

3. **No compiler warnings.**
   - Compiler builds must be clean: `0` warnings with `-Wall -Wextra -pedantic -std=c99`.
   - Do not ignore, suppress, or leave newly introduced warnings.

4. **No regressions / keep tests green.**
   - Run relevant tests after changes; full native suite must pass before push when feasible.
   - For memory-sensitive runtime changes, run Valgrind leak checks on affected cases.

5. **When touching limits/memory:**
   - Prefer dynamic buffers/arrays with explicit cap growth.
   - Keep ownership/lifetime clear (init/free/release/retain rules).
   - Update `development/DYNAMIC_LIMITS.md` when a static limit is found or resolved.
