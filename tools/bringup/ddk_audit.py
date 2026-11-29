#!/usr/bin/env python3
"""Preflight bringup auditor for Mali DDK libGLES_mali*.so binaries.

Validates ELF64 AArch64 relocation formats (RELR / APS2), cmpbe_v2 ABI probe
cleanliness, recovered pass hook counts (LIR, NewPM, LLVM 9/11 LegacyPM,
MachineFunctionPass), inferred cmpbe_chunks layout version, and default Mali
GPU ID. Gracefully inspects ELF32 ARMv7/Thumb-2 binaries and flags them as
requiring the 64-bit lib64 build for bionic2llvm lifting.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
from typing import Any, Dict, List

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ddk_probe import probe_ddk
from elf_aarch64 import ElfAArch64Binary
from pass_recover import recover_passes


def _audit_elf32_arm(so_path: str, data: bytes) -> Dict[str, Any]:
    """Inspect an ELF32 ARMv7/Thumb-2 Mali DDK binary without crashing."""
    e_shoff, _, _, _, _, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<IIHHHHHH", data, 32)
    vers = sorted(set(m.decode() for m in re.findall(rb"r\d+p\d+-[0-9a-z]+", data)))
    version = vers[-1] if vers else "unknown"
    chunks_ver = 32 if version.startswith("r32") else (38 if version.startswith("r38") else 44)
    relocs = []
    lir_n = 0
    exidx_n = 0
    if e_shoff + e_shnum * e_shentsize <= len(data):
        shstr_off = struct.unpack_from("<I", data, e_shoff + e_shstrndx * e_shentsize + 16)[0]
        secs: Dict[str, tuple[int, int, int]] = {}
        for i in range(e_shnum):
            sh_name, _, _, sh_addr, sh_offset, sh_size = struct.unpack_from("<IIIIII", data, e_shoff + i * e_shentsize)
            end = data.find(b"\x00", shstr_off + sh_name)
            secs[data[shstr_off + sh_name : end].decode("ascii", "replace")] = (sh_addr, sh_offset, sh_size)
        if ".relr.dyn" in secs:
            relocs.append("RELR")
        if ".rel.dyn" in secs:
            relocs.append("REL")
        if ".ARM.exidx" in secs:
            exidx_n = secs[".ARM.exidx"][2] // 8
        if all(k in secs for k in (".rodata", ".text", ".data.rel.ro")):
            ro_lo, ro_off, ro_sz = secs[".rodata"]
            ro_hi = ro_lo + ro_sz
            tx_lo, _, tx_sz = secs[".text"]
            tx_hi = tx_lo + tx_sz
            _, dr_off, dr_sz = secs[".data.rel.ro"]
            lir_re = re.compile(r"^[a-z][a-z0-9_]{2,55}$")
            seen = set()
            for off in range(0, dr_sz - 16, 4):
                name_va, kind, fn_va, z = struct.unpack_from("<IIII", data, dr_off + off)
                if not (ro_lo <= name_va < ro_hi and tx_lo <= fn_va < tx_hi and (fn_va & 1) == 1 and kind in (0, 1, 2) and z == 0):
                    continue
                fo = ro_off + (name_va - ro_lo)
                se = data.find(b"\x00", fo, fo + 64)
                if se == -1:
                    continue
                try:
                    nm = data[fo:se].decode("ascii")
                except Exception:
                    continue
                if lir_re.match(nm) and nm not in seen and ("_" in nm or nm in ("dce", "gvn", "licm", "sccp", "alloca2const")):
                    seen.add(nm)
                    lir_n += 1

    return {
        "so_path": so_path,
        "basename": os.path.basename(so_path),
        "arch": "ELF32/ARM32",
        "build_id": "elf32-arm",
        "version": version,
        "relocs": "+".join(relocs) if relocs else "none",
        "chunks_ver": chunks_ver,
        "default_gpu_id": None,
        "lir": lir_n,
        "newpm": 0,
        "legacy": 0,
        "mfp": 0,
        "total_hooks": lir_n,
        "exidx_funcs": exidx_n,
        "issues": [f"ELF32 ARMv7/Thumb-2 binary ({exidx_n} .ARM.exidx funcs); supply 64-bit lib64 AArch64 build for bionic2llvm lifting"],
        "ok": False,
        "elf32": True,
    }


def audit_ddk(so_path: str) -> Dict[str, Any]:
    with open(so_path, "rb") as f:
        hdr = f.read(20)
    if len(hdr) >= 20 and hdr[:4] == b"\x7fELF" and hdr[4] == 1 and hdr[5] == 1:
        with open(so_path, "rb") as f:
            return _audit_elf32_arm(so_path, f.read())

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
        "arch": "ELF64/AArch64",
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
        "elf32": False,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Preflight bringup audit across one or more Mali DDK binaries.")
    ap.add_argument("so_paths", nargs="+", help="Path(s) to libGLES_mali*.so")
    ap.add_argument("--json", action="store_true", help="Emit JSON report")
    ap.add_argument("--allow-elf32", action="store_true", help="Do not fail exit code on ELF32 ARM32 binaries")
    args = ap.parse_args()

    results = [audit_ddk(p) for p in args.so_paths]
    if args.json:
        print(json.dumps(results, indent=2))
    else:
        hdr = f"{'Binary':44s} {'Ver':13s} {'Relocs':9s} {'Chunks':6s} {'GPU_ID':8s} {'LIR':>4s} {'NPM':>4s} {'LEG':>4s} {'MFP':>4s} {'Tot':>4s}  Status"
        print(hdr)
        print("-" * len(hdr))
        for r in results:
            gpu = f"0x{r['default_gpu_id']:x}" if r["default_gpu_id"] else "auto"
            if r["ok"]:
                status = "PASS"
            elif r.get("elf32"):
                status = "ELF32 (need lib64)"
            else:
                status = f"FAIL ({len(r['issues'])})"
            print(
                f"{r['basename']:44s} {r['version']:13s} {r['relocs']:9s} "
                f"v{r['chunks_ver']:<5d} {gpu:8s} {r['lir']:4d} {r['newpm']:4d} "
                f"{r['legacy']:4d} {r['mfp']:4d} {r['total_hooks']:4d}  {status}"
            )
            for iss in r["issues"]:
                print(f"    [ISSUE] {iss}")

    all_ok = all(r["ok"] or (args.allow_elf32 and r.get("elf32")) for r in results)
    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
