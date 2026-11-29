#!/usr/bin/env python3
"""Preflight bringup auditor for AArch64 Mali DDK libGLES_mali*.so binaries.

Validates ELF relocation formats (RELR / APS2), cmpbe_v2 ABI probe cleanliness,
recovered pass hook counts (LIR, NewPM, LLVM 9 LegacyPM, MachineFunctionPass),
inferred cmpbe_chunks layout version, and default Mali GPU ID in a single pass.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from typing import Any, Dict, List

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ddk_probe import probe_ddk
from elf_aarch64 import ElfAArch64Binary
from pass_recover import recover_passes


def audit_ddk(so_path: str) -> Dict[str, Any]:
    elf = ElfAArch64Binary(so_path)
    info = probe_ddk(so_path)
    rec = recover_passes(so_path)

    rel_types = []
    if ".relr.dyn" in elf.sections:
        rel_types.append("RELR")
    if ".rela.dyn" in elf.sections:
        sec = elf.sections[".rela.dyn"]
        if sec.size >= 4 and elf.data[sec.offset : sec.offset + 4] == b"APS2":
            rel_types.append("APS2")
        else:
            rel_types.append("RELA")

    issues: List[str] = list(info["warnings"])
    abi = info["abi"]
    for req_key in (
        "ctx_malloc_offset",
        "ctx_free_offset",
        "ctx_gpu_id_offset",
        "ctx_spirv_flag_offset",
        "compile_out_results_stack_offset",
        "rva_mempool_tracker_init",
        "rva_mempool_init",
        "rva_mempool_alloc",
        "rva_chunk_stream_init_for_read",
        "rva_chunk_read_MBS2",
    ):
        if abi.get(req_key) is None:
            issues.append(f"Missing required ABI field: {req_key}")

    lir_n = len(rec["lir_passes"])
    npm_n = len(rec["newpm_passes"])
    leg_n = len(rec.get("legacy_passes", []))
    mfp_n = len(rec.get("mf_passes", []))
    if lir_n < 35:
        issues.append(f"Low LIR pass count: {lir_n} (< 35)")
    if (npm_n + leg_n + mfp_n) < 10:
        issues.append(f"Low LLVM/MIR pass count: newpm={npm_n}, legacy={leg_n}, mfp={mfp_n}")

    return {
        "so_path": so_path,
        "basename": os.path.basename(so_path),
        "build_id": info["build_id"][:12],
        "version": info["versions"][-1] if info["versions"] else "unknown",
        "relocs": "+".join(rel_types) if rel_types else "none",
        "chunks_ver": info.get("cmpbe_chunks_version", 54),
        "default_gpu_id": info.get("default_gpu_id"),
        "lir": lir_n,
        "newpm": npm_n,
        "legacy": leg_n,
        "mfp": mfp_n,
        "total_hooks": lir_n + npm_n + leg_n + mfp_n,
        "issues": issues,
        "ok": len(issues) == 0,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Preflight bringup audit across one or more Mali DDK binaries.")
    ap.add_argument("so_paths", nargs="+", help="Path(s) to AArch64 libGLES_mali*.so")
    ap.add_argument("--json", action="store_true", help="Emit JSON report")
    args = ap.parse_args()

    results = [audit_ddk(p) for p in args.so_paths]
    if args.json:
        print(json.dumps(results, indent=2))
    else:
        hdr = f"{'Binary':38s} {'Ver':13s} {'Relocs':9s} {'Chunks':6s} {'GPU_ID':8s} {'LIR':>4s} {'NPM':>4s} {'LEG':>4s} {'MFP':>4s} {'Tot':>4s}  Status"
        print(hdr)
        print("-" * len(hdr))
        for r in results:
            gpu = f"0x{r['default_gpu_id']:x}" if r["default_gpu_id"] else "auto"
            status = "PASS" if r["ok"] else f"FAIL ({len(r['issues'])})"
            print(
                f"{r['basename']:38s} {r['version']:13s} {r['relocs']:9s} "
                f"v{r['chunks_ver']:<5d} {gpu:8s} {r['lir']:4d} {r['newpm']:4d} "
                f"{r['legacy']:4d} {r['mfp']:4d} {r['total_hooks']:4d}  {status}"
            )
            for iss in r["issues"]:
                print(f"    [ISSUE] {iss}")

    return 0 if all(r["ok"] for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
