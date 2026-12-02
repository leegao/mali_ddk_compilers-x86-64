#!/usr/bin/env python3
"""Regression test: verify ddk_google_r54p3_compiler --emit lir-full emits non-zero BBs and LIR disassembly for module passes."""
import os
import re
import subprocess
import sys

def main() -> int:
    compiler = sys.argv[1]
    spv = sys.argv[2]
    res = subprocess.run([compiler, spv, "--emit", "lir-full"], capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(f"Compiler failed rc={res.returncode}:\n{res.stderr}\n")
        return 1
    out = res.stdout + "\n" + res.stderr
    headers = re.findall(r"=== \[CMPBE LIR PASS #(\d+): ([^\]]+)\] BBs=(\d+) LIRNodes=(\d+)", out)
    if len(headers) < 20:
        sys.stderr.write(f"Expected >=20 CMPBE LIR PASS headers, got {len(headers)}\n")
        return 1
    zero_passes = [(num, name) for num, name, bbs, nodes in headers if int(bbs) == 0 or int(nodes) == 0]
    if zero_passes:
        sys.stderr.write(f"Found passes with BBs=0 or LIRNodes=0: {zero_passes}\n")
        return 1
    required = {"split_blocks", "optimize_memcpy", "inline_functions", "tls2alloca"}
    seen = {name for _, name, _, _ in headers}
    missing = required - seen
    if missing:
        sys.stderr.write(f"Missing expected LIR passes: {sorted(missing)}\n")
        return 1
    # Ensure full disassembly blocks actually appear for module passes
    for pass_name in ("optimize_memcpy", "inline_functions", "tls2alloca"):
        m = re.search(rf"=== \[CMPBE LIR PASS #\d+: {pass_name}\].*?\n(.*?)(?=\n=== \[|$)", out, re.S)
        if not m or "bb.0" not in m.group(1):
            sys.stderr.write(f"Missing bb.0 LIR disassembly under {pass_name}\n")
            return 1
    print(f"[PASS] test_lir_full_no_zero_bbs ({len(headers)} LIR passes verified, 0 BBs=0)")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
