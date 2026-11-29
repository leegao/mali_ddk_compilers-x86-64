#!/usr/bin/env python3
"""Multi-DDK SPIR-V shader sweep & baseline comparison runner.

Sweeps a directory of .spv shaders against a ddk_<vendor>_<ver>_compiler binary,
recording pass/fail, return code, crash RVA (if any), compile latency, Valhall
ISA instruction count, and .rodata size into a JSON report.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import subprocess
import sys
import concurrent.futures
import time

RE_INSN = re.compile(r"^\s*\d+\s+\[0x[0-9a-fA-F]+\]")
RE_RODATA = re.compile(r"^\.rodata:\s*//\s*(\d+)\s*bytes")
RE_GUEST_RVA = re.compile(r"guest_rva=(0x[0-9a-fA-F]+)")
RE_CRASH = re.compile(r"CRASH sig=(\d+) addr=(0x[0-9a-fA-F]+)")


def run_one(compiler_bin: str, spv: str, env: dict, timeout: int) -> dict:
    name = os.path.basename(spv)
    stage = "frag" if "_frag_" in name else ("vert" if "_vert_" in name else ("comp" if "_comp_" in name else "auto"))
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            [compiler_bin, spv],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
        )
        dt_ms = round((time.monotonic() - t0) * 1000.0, 1)
        out = proc.stdout or ""
        err = proc.stderr or ""
        ok = proc.returncode == 0 and "=== [Valhall ISA" in out
        insns = 0
        rodata = 0
        if ok:
            for line in out.splitlines():
                if RE_INSN.match(line):
                    insns += 1
                else:
                    m = RE_RODATA.match(line)
                    if m:
                        rodata = int(m.group(1))
        crash_rva = ""
        crash_sig = ""
        if not ok:
            m = RE_GUEST_RVA.search(err)
            if m:
                crash_rva = m.group(1)
            m2 = RE_CRASH.search(err)
            if m2:
                crash_sig = f"SIG{m2.group(1)}@{m2.group(2)}"
        err_tail = ""
        if not ok:
            lines = [l.strip() for l in (err or out).splitlines() if l.strip()]
            err_tail = lines[-1][:140] if lines else ""
        return {
            "shader": name,
            "stage": stage,
            "ok": ok,
            "rc": proc.returncode,
            "ms": dt_ms,
            "insns": insns,
            "rodata": rodata,
            "crash_sig": crash_sig,
            "crash_rva": crash_rva,
            "err_tail": err_tail,
        }
    except subprocess.TimeoutExpired:
        return {
            "shader": name,
            "stage": stage,
            "ok": False,
            "rc": -9,
            "ms": float(timeout * 1000),
            "insns": 0,
            "rodata": 0,
            "crash_sig": "TIMEOUT",
            "crash_rva": "",
            "err_tail": f"TIMEOUT ({timeout}s)",
        }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("compiler_bin")
    ap.add_argument("shader_dir")
    ap.add_argument("--tag", required=True)
    ap.add_argument("--jit-cache", required=True)
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--timeout", type=int, default=45)
    ap.add_argument("--warmup-timeout", type=int, default=180)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--workers", type=int, default=1)
    args = ap.parse_args()

    spvs = sorted(glob.glob(os.path.join(args.shader_dir, "*.spv")))
    if args.limit > 0:
        spvs = spvs[: args.limit]
    if not spvs:
        print(f"ERROR: no .spv files in {args.shader_dir}", file=sys.stderr)
        return 1

    env = os.environ.copy()
    env["MALI_AOT_JIT_CACHE"] = args.jit_cache
    os.makedirs(args.jit_cache, exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(args.out_json)), exist_ok=True)

    # Warmup 1 frag + 1 vert + 1 comp with generous timeout so cold JIT finishes cleanly
    warmed = set()
    for st in ("_frag_", "_vert_", "_comp_"):
        cand = next((s for s in spvs if st in os.path.basename(s)), None)
        if cand:
            warmed.add(cand)
            r = run_one(args.compiler_bin, cand, env, args.warmup_timeout)
            print(f"  [warmup {args.tag}] {r['shader'][:38]:38s} {'PASS' if r['ok'] else 'FAIL'} rc={r['rc']} {r['ms']:.0f}ms insns={r['insns']}", flush=True)

    results = [None] * len(spvs)
    t_start = time.monotonic()
    passed = 0
    done = 0
    if args.workers <= 1:
        for i, spv in enumerate(spvs, 1):
            r = run_one(args.compiler_bin, spv, env, args.timeout)
            results[i - 1] = r
            done += 1
            if r["ok"]:
                passed += 1
            if done % 50 == 0 or done == len(spvs):
                print(f"  [{args.tag}] {done}/{len(spvs)} done: passed={passed}/{done} ({100.0*passed/done:.1f}%) elapsed={time.monotonic()-t_start:.1f}s", flush=True)
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
            fut_map = {ex.submit(run_one, args.compiler_bin, spv, env, args.timeout): idx for idx, spv in enumerate(spvs)}
            for fut in concurrent.futures.as_completed(fut_map):
                idx = fut_map[fut]
                r = fut.result()
                results[idx] = r
                done += 1
                if r["ok"]:
                    passed += 1
                if done % 50 == 0 or done == len(spvs):
                    print(f"  [{args.tag}] {done}/{len(spvs)} done: passed={passed}/{done} ({100.0*passed/done:.1f}%) elapsed={time.monotonic()-t_start:.1f}s", flush=True)

    total_s = round(time.monotonic() - t_start, 2)
    payload = {
        "tag": args.tag,
        "compiler_bin": os.path.basename(args.compiler_bin),
        "total": len(results),
        "passed": passed,
        "failed": len(results) - passed,
        "pass_rate_pct": round(100.0 * passed / len(results), 2),
        "total_sec": total_s,
        "results": results,
    }
    with open(args.out_json, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)
    print(f"=== Sweep {args.tag}: {passed}/{len(results)} ({payload['pass_rate_pct']}%) in {total_s}s -> {args.out_json} ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
