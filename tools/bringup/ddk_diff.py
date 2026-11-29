#!/usr/bin/env python3
"""Cross-DDK ABI and pass-pipeline diff tool for Mali bringup."""

from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ddk_probe import probe_ddk
from pass_recover import recover_passes


def _fmt(v) -> str:
    if v is None:
        return "MISSING"
    if isinstance(v, int):
        return f"0x{v:x}"
    return str(v)


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare two or more Mali libGLES_mali*.so binaries.")
    ap.add_argument("so_paths", nargs="+", help="Paths to AArch64 libGLES_mali*.so binaries")
    args = ap.parse_args()

    probes = [probe_ddk(p) for p in args.so_paths]
    passes = [recover_passes(p) for p in args.so_paths]

    labels = [os.path.basename(p) for p in args.so_paths]
    col_w = max(24, *(len(l) + 2 for l in labels))
    print(f"{'Field':28s}" + "".join(f"{l:{col_w}s}" for l in labels))
    print("-" * (28 + col_w * len(labels)))

    rows = [
        ("vendor", [p["vendor"] for p in probes]),
        ("version", [",".join(p["versions"][:1]) or "?" for p in probes]),
        ("build_id", [p["build_id"][:12] for p in probes]),
        ("stripped", [str(p["stripped"]) for p in probes]),
        ("plt_count", [str(p["sections"]["plt_count"]) for p in probes]),
        ("ctx_malloc_offset", [_fmt(p["abi"]["ctx_malloc_offset"]) for p in probes]),
        ("ctx_free_offset", [_fmt(p["abi"]["ctx_free_offset"]) for p in probes]),
        ("ctx_gpu_id_offset", [_fmt(p["abi"]["ctx_gpu_id_offset"]) for p in probes]),
        ("ctx_spirv_flag_offset", [_fmt(p["abi"]["ctx_spirv_flag_offset"]) for p in probes]),
        ("out_results_stack_off", [_fmt(p["abi"]["compile_out_results_stack_offset"]) for p in probes]),
        ("mempool_init_ok_val", [str(p["abi"]["mempool_init_ok_val"]) for p in probes]),
        ("lir_passes_recovered", [str(len(r["lir_passes"])) for r in passes]),
        ("newpm_passes_recovered", [str(len(r["newpm_passes"])) for r in passes]),
        ("mf_passes_recovered", [str(len(r.get("mf_passes", []))) for r in passes]),
    ]
    for name, vals in rows:
        flag = "  [DIFF]" if len(set(vals)) > 1 and name.startswith(("ctx_", "mempool_", "out_results")) else ""
        print(f"{name:28s}" + "".join(f"{v:{col_w}s}" for v in vals) + flag)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
