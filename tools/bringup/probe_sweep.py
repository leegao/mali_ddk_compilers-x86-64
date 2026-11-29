#!/usr/bin/env python3
"""Bringup verification sweep over synthesized SPIR-V shader probes."""

from __future__ import annotations

import argparse
import glob
import os
import subprocess
import sys
import time


def main() -> int:
    ap = argparse.ArgumentParser(description="Sweep synthesized SPIR-V probes against a ddk_*_compiler binary.")
    ap.add_argument("compiler_bin", help="Path to ddk_<vendor>_<ver>_compiler executable")
    ap.add_argument("probe_dir", help="Directory containing *.spv probe files")
    ap.add_argument("--jit-cache", required=True, help="Executable-mounted MALI_AOT_JIT_CACHE root directory")
    ap.add_argument("--limit", type=int, default=0, help="Optional max number of probes to run (0 = all)")
    ap.add_argument("--timeout", type=int, default=45, help="Per-probe timeout in seconds")
    args = ap.parse_args()

    probes = sorted(glob.glob(os.path.join(args.probe_dir, "**", "*.spv"), recursive=True))
    if args.limit > 0:
        probes = probes[: args.limit]
    if not probes:
        print(f"ERROR: no .spv files found under {args.probe_dir}", file=sys.stderr)
        return 1

    env = os.environ.copy()
    env["MALI_AOT_JIT_CACHE"] = args.jit_cache
    os.makedirs(args.jit_cache, exist_ok=True)

    passed = 0
    failed = []
    t_start = time.monotonic()
    for idx, spv in enumerate(probes, 1):
        name = os.path.basename(spv)
        stage = "frag" if ("frag" in name or name == "nop.spv") else ("vert" if "vert" in name else "comp")
        t0 = time.monotonic()
        try:
            proc = subprocess.run(
                [args.compiler_bin, spv],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=args.timeout,
            )
            dt = time.monotonic() - t0
            ok = proc.returncode == 0 and "=== [Valhall ISA" in proc.stdout
            if ok:
                passed += 1
            else:
                failed.append((name, proc.returncode, dt, (proc.stderr or proc.stdout).splitlines()[-1:] ))
        except subprocess.TimeoutExpired:
            failed.append((name, -9, float(args.timeout), ["TIMEOUT"]))

    total_dt = time.monotonic() - t_start
    print(f"=== Probe Sweep: {os.path.basename(args.compiler_bin)} ===")
    print(f"  Passed : {passed}/{len(probes)} ({100.0 * passed / len(probes):.1f}%) in {total_dt:.1f}s")
    if failed:
        print(f"  Failed ({len(failed)}):")
        for name, rc, dt, tail in failed[:15]:
            msg = tail[0] if tail else ""
            print(f"    - {name:32s} rc={rc} ({dt:.1f}s) {msg[:80]}")
    return 0 if not failed else 1


if __name__ == "__main__":
    raise SystemExit(main())
