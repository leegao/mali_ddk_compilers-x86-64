#!/usr/bin/env python3
"""Single-function differential runner: bionic2llvm AOT/JIT vs. qemu-aarch64."""

import argparse
import json
import os
import random
import subprocess
import sys
from typing import Any, Dict, List, Tuple


def run_backend(cmd: List[str], timeout_s: int) -> Tuple[int, Dict[str, Any], str]:
    proc = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout_s,
    )
    if proc.returncode != 0:
        return proc.returncode, {}, proc.stderr
    try:
        return 0, json.loads(proc.stdout), proc.stderr
    except json.JSONDecodeError as exc:
        return -1, {}, f"JSON parse error: {exc}\nstdout={proc.stdout}\nstderr={proc.stderr}"


def compare_states(
    aot: Dict[str, Any],
    qemu: Dict[str, Any],
    check_gprs: List[int],
    check_vecs: List[int],
) -> List[str]:
    diffs: List[str] = []
    if aot["sp"] != qemu["sp"]:
        diffs.append(f"sp: AOT={aot['sp']}  QEMU={qemu['sp']}")
    for idx in check_gprs:
        if aot["x"][idx] != qemu["x"][idx]:
            diffs.append(f"x{idx}: AOT={aot['x'][idx]}  QEMU={qemu['x'][idx]}")
    for idx in check_vecs:
        if aot["v"][idx] != qemu["v"][idx]:
            diffs.append(f"v{idx}: AOT={aot['v'][idx]}  QEMU={qemu['v'][idx]}")
    all_addrs = sorted(set(aot.get("mem", {}).keys()) | set(qemu.get("mem", {}).keys()))
    for addr in all_addrs:
        am = aot.get("mem", {}).get(addr)
        qm = qemu.get("mem", {}).get(addr)
        if am != qm:
            diffs.append(f"mem[{addr}]:\n    AOT ={am}\n    QEMU={qm}")
    return diffs


def build_common_args(args: argparse.Namespace, reg_overrides: Dict[str, str]) -> List[str]:
    out = ["--so", args.so, "--rva", args.rva]
    if args.sp:
        out += ["--sp", args.sp]
    for reg, val in reg_overrides.items():
        out += [f"--{reg}", val]
    for m in args.mem:
        out += ["--mem", m]
    for w in args.watch:
        out += ["--watch", w]
    return out


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Differential unit runner comparing bionic2llvm AOT/JIT vs qemu-aarch64."
    )
    parser.add_argument("--so", required=True, help="Path to AArch64 shared library (e.g. ddk/libGLES_mali.so)")
    parser.add_argument("--rva", required=True, help="Hex RVA of target function (e.g. 0x12340)")
    parser.add_argument("--aot-runner", default="./build/aot_unit_runner", help="Path to aot_unit_runner binary")
    parser.add_argument("--jit-lib", required=True, help="Path to libmali_jit.so")
    parser.add_argument("--cache-dir", default=".diff_jit_cache", help="JIT cache directory")
    parser.add_argument("--max-funcs", type=int, default=16, help="Max functions in JIT subgraph")
    parser.add_argument("--max-depth", type=int, default=2, help="Max call depth in JIT subgraph")
    parser.add_argument("--qemu", default="qemu-aarch64-static", help="Path to qemu-aarch64 binary")
    parser.add_argument("--qemu-sysroot", default="", help="Optional -L sysroot for dynamically linked qemu_unit_harness")
    parser.add_argument("--qemu-harness", default="./build/qemu_unit_harness", help="Path to AArch64 qemu_unit_harness")
    parser.add_argument("--sp", default="", help="Initial guest SP")
    parser.add_argument("--reg", action="append", default=[], help="Register init, e.g. x0=0x1234 or v0=001122...")
    parser.add_argument("--mem", action="append", default=[], help="Pre-populated memory: <hex_addr>:<hex_bytes>")
    parser.add_argument("--watch", action="append", default=[], help="Watch-only memory: <hex_addr>:<dec_len>")
    parser.add_argument("--check-gprs", default="0,1,19,20,21,22,23,24,25,26,27,28",
                        help="Comma-separated GPR indices to compare (default: AAPCS64 return + callee-saved)")
    parser.add_argument("--check-vecs", default="0,1,2,3,4,5,6,7",
                        help="Comma-separated SIMD vector indices to compare (default: v0..v7)")
    parser.add_argument("--strict-scratch", action="store_true",
                        help="Also compare caller-saved scratch GPRs x0..x28 and v0..v31")
    parser.add_argument("--fuzz", type=int, default=0, help="Run N randomized input trials on --fuzz-regs")
    parser.add_argument("--fuzz-regs", default="x0,x1", help="Comma-separated GPRs to randomize in --fuzz mode")
    parser.add_argument("--seed", type=int, default=42, help="PRNG seed for --fuzz mode")
    parser.add_argument("--timeout", type=int, default=30, help="Per-run timeout in seconds")
    args = parser.parse_args()

    if args.strict_scratch:
        check_gprs = list(range(29))
        check_vecs = list(range(32))
    else:
        check_gprs = [int(x) for x in args.check_gprs.split(",") if x.strip()]
        check_vecs = [int(x) for x in args.check_vecs.split(",") if x.strip()]

    base_regs: Dict[str, str] = {}
    for item in args.reg:
        if "=" not in item:
            print(f"Invalid --reg '{item}', expected name=value", file=sys.stderr)
            return 2
        k, v = item.split("=", 1)
        base_regs[k.strip()] = v.strip()

    trials: List[Dict[str, str]] = []
    if args.fuzz > 0:
        rng = random.Random(args.seed)
        fuzz_regs = [r.strip() for r in args.fuzz_regs.split(",") if r.strip()]
        edge_vals = [0, 1, 2, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF]
        for t in range(args.fuzz):
            reg_map = dict(base_regs)
            for r in fuzz_regs:
                val = edge_vals[t] if t < len(edge_vals) else rng.getrandbits(64)
                reg_map[r] = hex(val)
            trials.append(reg_map)
    else:
        trials.append(base_regs)

    failures = 0
    for idx, reg_map in enumerate(trials):
        common = build_common_args(args, reg_map)
        aot_cmd = [
            args.aot_runner,
            "--jit-lib", args.jit_lib,
            "--cache-dir", args.cache_dir,
            "--max-funcs", str(args.max_funcs),
            "--max-depth", str(args.max_depth),
        ] + common

        qemu_cmd = [args.qemu]
        if args.qemu_sysroot:
            qemu_cmd += ["-L", args.qemu_sysroot]
        qemu_cmd += [args.qemu_harness] + common

        aot_rc, aot_res, aot_err = run_backend(aot_cmd, args.timeout)
        qemu_rc, qemu_res, qemu_err = run_backend(qemu_cmd, args.timeout)

        if aot_rc != 0 or qemu_rc != 0:
            failures += 1
            print(f"[FAIL] trial={idx} regs={reg_map} aot_rc={aot_rc} qemu_rc={qemu_rc}")
            if aot_err.strip():
                print(f"  AOT stderr:\n{aot_err.strip()}")
            if qemu_err.strip():
                print(f"  QEMU stderr:\n{qemu_err.strip()}")
            continue

        diffs = compare_states(aot_res, qemu_res, check_gprs, check_vecs)
        if diffs:
            failures += 1
            print(f"[DIFF] trial={idx} rva={args.rva} regs={reg_map}")
            for d in diffs:
                print(f"  {d}")
        else:
            print(f"[PASS] trial={idx} rva={args.rva} regs={reg_map} -> x0={aot_res['x'][0]}")

    print(f"Summary: {len(trials) - failures}/{len(trials)} passed for rva={args.rva}")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
