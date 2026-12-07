#!/usr/bin/env python3
"""Deterministic GC fuzz/soak harness (item 19 / Phase 4).

Generates seeded random Lightning programs that stress allocation/copy/slice/
for-in/cycle/string churn, then runs each under plain, LTNG_GC=1, and
LTNG_GC=force. When clang is available, also runs ASan builds.

This is machine-checked in the sense that invariants/results are checked
automatically (exit code, output equivalence across modes, ASan/leak errors).
It is NOT a formal theorem-proof.

Usage:
  python3 development/tests/gc_fuzz_harness.py [--cases N] [--seed S] [--asan]
"""
from __future__ import annotations

import argparse
import difflib
import os
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
COMPILER = ROOT / "source_code/builds/bin/ltng"


def run(cmd, *, env=None, timeout=60, input_bytes=None):
    return subprocess.run(cmd, env=env, input=input_bytes, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=timeout)


def build_compiler_bin(tmp: Path) -> Path:
    if not COMPILER.exists():
        print(f"compiler not found: {COMPILER}", file=sys.stderr)
        print("build with: (cd source_code/compiler && make clean && make -j4)", file=sys.stderr)
        sys.exit(2)
    dst = tmp / "ltng"
    shutil.copy2(COMPILER, dst)
    dst.chmod(0o755)
    return dst


def emit_c(compiler: Path, src: Path, c_path: Path, tmp: Path) -> None:
    env = os.environ.copy()
    env["LTNG_BOLT"] = "1"
    p = run([str(compiler), "--emit-c", str(src), str(c_path)], env=env, timeout=60)
    if p.returncode != 0:
        (tmp / "emit.err").write_bytes(p.stderr + p.stdout)
        raise RuntimeError(f"emit failed for {src.name}:\n{p.stderr.decode(errors='ignore')[-400:]}")


def compile_c(c_path: Path, bin_path: Path, *, asan: bool) -> None:
    cmd = ["clang" if asan else "cc"]
    if asan:
        cmd += ["-fsanitize=address", "-fno-omit-frame-pointer"]
    cmd += ["-g", "-O1", "-o", str(bin_path), str(c_path), "-lm"]
    p = run(cmd, timeout=120)
    if p.returncode != 0:
        raise RuntimeError(f"C compile failed ({'asan' if asan else 'plain'}):\n{p.stderr.decode(errors='ignore')[-800:]}")


def run_bin(bin_path: Path, *, gc_mode: str | None) -> tuple[int, str, str]:
    env = os.environ.copy()
    if gc_mode is None:
        env.pop("LTNG_GC", None)
    else:
        env["LTNG_GC"] = gc_mode
    env["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=1"
    p = run([str(bin_path)], env=env, timeout=30)
    return p.returncode, p.stdout.decode(errors="ignore"), p.stderr.decode(errors="ignore")


def assert_same(name: str, ref: str, got: str, *, mode: str) -> None:
    if ref == got:
        return
    diff = "".join(difflib.unified_diff(ref.splitlines(keepends=True), got.splitlines(keepends=True),
                                        fromfile=f"{name}.plain", tofile=f"{name}.{mode}"))
    raise RuntimeError(f"output mismatch {name} mode={mode}\n{diff[:1200]}")


def gen_program(rng: random.Random, idx: int) -> str:
    n = rng.randint(3, 7)
    vars_ = [f"a{i}" for i in range(n)]
    lines: list[str] = []
    lines.append(f"let total = {rng.randint(0, 5)}")
    for v in vars_:
        vals = ", ".join(str(rng.randint(-3, 9)) for _ in range(rng.randint(2, 5)))
        lines.append(f"let {v} = [{vals}]")
    # churn loops
    loops = rng.randint(2, 4)
    for li in range(loops):
        iters = rng.randint(30, 120)
        v = vars_[rng.randrange(n)]
        w = vars_[rng.randrange(n)]
        lines.append(f"let i{li} = 0")
        lines.append(f"while (i{li} < {iters}) " + "{")
        lines.append(f"  let c{li} = {v}.copy()")
        lines.append(f"  c{li}.push(i{li})")
        start = rng.randint(1, 2)
        end = start + rng.randint(1, 2)
        lines.append(f"  let s{li} = c{li}.slice({start}, {end})")
        lines.append(f"  for (x{li} in s{li}) " + "{")
        lines.append(f"    set total = total + x{li}")
        lines.append("  }")
        if rng.random() < 0.5:
            lines.append(f"  let t{li} = {w}.copy()")
            lines.append(f"  t{li}.push(total)")
        if rng.random() < 0.35:
            lines.append(f"  let aa{li} = [i{li}]")
            lines.append(f"  let bb{li} = [total]")
            lines.append(f"  aa{li}.push(bb{li})")
            lines.append(f"  bb{li}.push(aa{li})")
        lines.append(f"  set i{li} = i{li} + 1")
        lines.append("}")
    # function churn
    lines.append("function mk(v) {")
    lines.append("  let r = [v, v + 1, v + 2]")
    lines.append("  return r.copy()")
    lines.append("}")
    lines.append("let j = 0")
    lines.append("while (j < 60) {")
    lines.append("  let p = mk(j)")
    lines.append("  p.push(j)")
    lines.append("  for (q in p.copy()) { set total = total + q }")
    lines.append("  set j = j + 1")
    lines.append("}")
    # string churn
    lines.append('let s = ""')
    lines.append("let k = 0")
    lines.append("while (k < 40) { set s = \"v\" + k\n  set k = k + 1 }")
    lines.append("write(total)")
    lines.append("write(s)")
    lines.append("write(\"ok\")")
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", type=int, default=20)
    ap.add_argument("--seed", type=int, default=20261207)
    ap.add_argument("--asan", action="store_true", help="also compile/run ASan builds (requires clang)")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    tmp_root = Path(tempfile.mkdtemp(prefix="ltng_gc_fuzz_"))
    try:
        compiler = build_compiler_bin(tmp_root)
        asan = args.asan and shutil.which("clang") is not None
        rng = random.Random(args.seed)
        for i in range(args.cases):
            name = f"case_{i:03d}"
            src = tmp_root / f"{name}.ltng"
            src.write_text(gen_program(rng, i))
            c_path = tmp_root / f"{name}.c"
            emit_c(compiler, src, c_path, tmp_root)
            plain_bin = tmp_root / f"{name}.plain"
            compile_c(c_path, plain_bin, asan=False)
            rc, out, err = run_bin(plain_bin, gc_mode=None)
            if rc != 0:
                raise RuntimeError(f"{name} plain run failed rc={rc}\n{err[-800:]}")
            ref = out
            for mode in ["1", "force"]:
                rc2, out2, err2 = run_bin(plain_bin, gc_mode=mode)
                if rc2 != 0:
                    raise RuntimeError(f"{name} gc={mode} run failed rc={rc2}\n{err2[-800:]}")
                assert_same(name, ref, out2, mode=f"gc{mode}")
            if asan:
                asan_bin = tmp_root / f"{name}.asan"
                compile_c(c_path, asan_bin, asan=True)
                rc3, out3, err3 = run_bin(asan_bin, gc_mode=None)
                if rc3 != 0:
                    raise RuntimeError(f"{name} asan plain failed rc={rc3}\n{err3[-800:]}")
                assert_same(name, ref, out3, mode="asan_plain")
                for mode in ["1", "force"]:
                    rc4, out4, err4 = run_bin(asan_bin, gc_mode=mode)
                    if rc4 != 0:
                        raise RuntimeError(f"{name} asan gc={mode} failed rc={rc4}\n{err4[-800:]}")
                    assert_same(name, ref, out4, mode=f"asan_gc{mode}")
            print(f"ok {name}")
        print(f"GC fuzz harness: PASS ({args.cases} cases, seed={args.seed}, asan={asan})")
        return 0
    finally:
        if args.keep:
            print(f"kept {tmp_root}")
        else:
            shutil.rmtree(tmp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
