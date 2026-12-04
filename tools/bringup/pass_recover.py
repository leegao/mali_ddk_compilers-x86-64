#!/usr/bin/env python3
"""Automated pass-name & hook-slot recovery for stripped Mali DDK binaries.

Recovers:
  1. CMPBE LIR pass descriptors in .data.rel.ro (32-byte struct: +0x00 name ptr, +0x10 fn ptr)
  2. LLVM NewPM PassModel vtable slots in .data.rel.ro (slot+16 = name() StringRef getter)

Emits either structured JSON or a C++ PassHookSpec array consumable directly by
src/ddk_compiler/r54p3_pass_hooks.cpp so --passes / --stop-at / --list-passes
work even on 100% stripped vendor DDKs.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
from typing import Any, Dict, List, Optional

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elf_aarch64 import ElfAArch64Binary, decode_add_imm64, decode_adrp

# Canonical LIR pass names known across Mali Valhall r38p1..r54p3.
# Any additional 32-byte descriptor in the same contiguous table is also picked up automatically.
KNOWN_LIR_MODULE_PASSES = {
    "geometry_static_vertex_count",
    "inline_functions",
    "optimize_memcpy",
    "program_metadata_pass",
    "tls2alloca",
    "workgroup2alloca",
    "spirv_addr_alloc",
    "spirv_per_stage_caching",
}

LIR_NAME_RE = re.compile(r"^[a-z][a-z0-9_]{2,48}$")
NEWPM_NAME_RE = re.compile(r"^(?:Mali|Valhall|Bifrost|mali-|valhall-)[A-Za-z0-9_-]{2,48}$|^(?:DCEPass|GVNPass|SLPVectorizerPass|LoopUnrollPass|EarlyCSEPass|ADCEPass|InstCombinePass|SimplifyCFGPass|SROAPass)$")
LEGACY_PASS_NAME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9 _-]{2,71}$")
LEGACY_BAD_SUBSTRS = ("not implemented", "__ieee", "llvm.", "Error", "Failed")

NEWPM_MODULE_PASSES = {
    "ValhallOptimizeFunctionCall",
    "MaliIDVSVariants",
    "MaliCodeGenPrepare",
    "MaliPilotShader",
    "ValhallOptimizeFunctionCallArgs",
    "MaliIndexAllocation",
    "mali-sink-eos-intrinsics",
    "mali-expand-lib-calls",
    "MaliUniformAllocation",
}


def _decode_stringref_getter(elf: ElfAArch64Binary, fn_va: int) -> Optional[str]:
    """Decode a tiny AArch64 StringRef getter (`adrp x0; add x0, x0, #lo; ...; ret`)."""
    page = None
    str_va = None
    for i in range(10):
        pc = fn_va + i * 4
        w = elf.read_u32(pc)
        if w is None:
            return None
        adrp = decode_adrp(pc, w)
        if adrp and adrp[0] == 0:
            page = adrp[1]
            continue
        if page is not None:
            add64 = decode_add_imm64(w)
            if add64 and add64[0] == 0 and add64[1] == 0:
                str_va = page + add64[2]
                continue
        if w == 0xD65F03C0:  # ret
            if str_va is not None:
                return elf.read_cstr(str_va)
            return None
    return None


def recover_passes(so_path: str) -> Dict[str, Any]:
    elf = ElfAArch64Binary(so_path)
    dr = elf.sections.get(".data.rel.ro")
    ro = elf.sections.get(".rodata")
    text = elf.sections.get(".text")
    if not dr or not ro or not text:
        raise RuntimeError(f"{so_path}: missing required ELF sections (.data.rel.ro/.rodata/.text)")

    ro_lo, ro_hi = ro.vaddr, ro.vaddr + ro.size
    tx_lo, tx_hi = text.vaddr, text.vaddr + text.size

    lir_passes: List[Dict[str, Any]] = []
    seen_lir = set()

    # Pass 1: Scan .data.rel.ro for CMPBE LIR 32-byte pass descriptors:
    #   +0x00: const char* name (in .rodata, lowercase_snake_case)
    #   +0x08: flags/metadata (small integer or NULL, NOT a .text pointer)
    #   +0x10: run function pointer (in .text, 4-byte aligned)
    #   +0x18: flags/kind/extra (small integer or NULL)
    for off in range(0, dr.size - 24, 8):
        w0, w1, w2, w3 = struct.unpack_from("<QQQQ", elf.data, dr.offset + off)
        if not (ro_lo <= w0 < ro_hi):
            continue
        if not (tx_lo <= w2 < tx_hi) or (w2 & 3) != 0:
            continue
        if w1 > 0xFFFF or w3 > 0xFFFF:
            continue
        name = elf.read_cstr(w0, 64)
        if not name or not LIR_NAME_RE.match(name):
            continue
        # Require at least one underscore or known single-word LIR pass name
        if "_" not in name and name not in ("alloca2const", "mem2reg", "vectorizer", "tls2alloca", "workgroup2alloca"):
            continue
        if name in seen_lir:
            continue
        seen_lir.add(name)
        desc_rva = dr.vaddr + off
        lir_passes.append(
            {
                "name": name,
                "desc_rva": desc_rva,
                "patch_rva": desc_rva + 16,
                "fn_rva": w2,
                "lir_kind": 0 if name in KNOWN_LIR_MODULE_PASSES else 1,
            }
        )

    # Pass 2: Scan .data.rel.ro for both NewPM PassModel vtables and MachineFunctionPass vtables.
    #   - MachineFunctionPass vtable: getPassName() at `off` is followed by 17 consecutive .text
    #     slots, with runOnMachineFunction() at `off + 0x88` (verified across r38p1..r54p3).
    #   - NewPM PassModel vtable: name() at `off` is the final virtual slot (`off + 8` is 0 or
    #     non-.text RTTI/vtable-header), and PassModel::run() is at `off - 16`.
    newpm_passes: List[Dict[str, Any]] = []
    legacy_passes: List[Dict[str, Any]] = []
    mf_passes: List[Dict[str, Any]] = []
    seen_npm = set()
    seen_leg = set()
    seen_mf = set()

    # Detect LLVM 9 vs LLVM 15+ MFP vtable layout via unique-target frequency:
    # - LLVM 15+ has >=15 distinct runOnMachineFunction (+0x88) sharing MFP::runOnFunction at +0x80.
    # - LLVM 9 (e.g. r32p1-jm) has MFP::runOnFunction at +0x78 (with a distinct s15 != s14) and runOnMachineFunction at +0x80.
    s14_freq: Dict[int, int] = {}
    s15_to_s16: Dict[int, set] = {}
    s16_to_s17: Dict[int, set] = {}
    candidates = []
    for off in range(16, dr.size - 0xA0, 8):
        name_fn = struct.unpack_from("<Q", elf.data, dr.offset + off)[0]
        if not (tx_lo <= name_fn < tx_hi) or (name_fn & 3) != 0:
            continue
        pname = _decode_stringref_getter(elf, name_fn)
        if not pname or not LEGACY_PASS_NAME_RE.match(pname):
            continue
        if any(bad in pname for bad in LEGACY_BAD_SUBSTRS):
            continue
        candidates.append((off, name_fn, pname))
        # Check whether this looks like a Pass vtable (slots +0x08..+0x78 all in .text)
        if all(tx_lo <= struct.unpack_from("<Q", elf.data, dr.offset + off + k * 8)[0] < tx_hi for k in range(1, 16)):
            s14 = struct.unpack_from("<Q", elf.data, dr.offset + off + 0x70)[0]
            s14_freq[s14] = s14_freq.get(s14, 0) + 1
            s15 = struct.unpack_from("<Q", elf.data, dr.offset + off + 0x78)[0]
            s16 = struct.unpack_from("<Q", elf.data, dr.offset + off + 0x80)[0]
            s17 = struct.unpack_from("<Q", elf.data, dr.offset + off + 0x88)[0]
            if tx_lo <= s16 < tx_hi and (s16 & 3) == 0:
                # Only count true getPassName() alignment where slot -0x08 is NOT also a getPassName()
                prev_fn = struct.unpack_from("<Q", elf.data, dr.offset + off - 8)[0]
                if not (tx_lo <= prev_fn < tx_hi and _decode_stringref_getter(elf, prev_fn)):
                    s15_to_s16.setdefault(s15, set()).add(s16)
                    if tx_lo <= s17 < tx_hi and (s17 & 3) == 0:
                        s16_to_s17.setdefault(s16, set()).add(s17)

    max_llvm15_mfp = max((len(v) for v in s16_to_s17.values()), default=0)
    llvm9_mfp_tramp = None
    if max_llvm15_mfp < 15 and s15_to_s16:
        # Exclude any function that is primarily an LLVM Pass slot-14 method (e.g. shifted vtable matches)
        filtered = {k: v for k, v in s15_to_s16.items() if s14_freq.get(k, 0) < 10}
        if filtered:
            top_fn, top_set = max(filtered.items(), key=lambda kv: len(kv[1]))
            if len(top_set) >= 10:
                llvm9_mfp_tramp = top_fn

    for off, name_fn, pname in candidates:
        if llvm9_mfp_tramp is not None:
            s15 = struct.unpack_from("<Q", elf.data, dr.offset + off + 0x78)[0]
            s16 = struct.unpack_from("<Q", elf.data, dr.offset + off + 0x80)[0]
            if s15 == llvm9_mfp_tramp and (tx_lo <= s16 < tx_hi) and (s16 & 3) == 0:
                if pname not in seen_mf:
                    seen_mf.add(pname)
                    mf_passes.append(
                        {
                            "name": pname,
                            "patch_rva": dr.vaddr + off + 0x80,
                            "run_fn_rva": s16,
                            "name_fn_rva": name_fn,
                        }
                    )
                continue
            if (tx_lo <= s15 < tx_hi) and (s15 & 3) == 0 and s16 == 0:
                lp_slots = [struct.unpack_from("<Q", elf.data, dr.offset + off + k * 8)[0] for k in range(1, 16)]
                if all(tx_lo <= v < tx_hi and (v & 3) == 0 for v in lp_slots):
                    if pname not in seen_leg:
                        seen_leg.add(pname)
                        legacy_passes.append(
                            {
                                "name": pname,
                                "patch_rva": dr.vaddr + off + 0x78,
                                "run_fn_rva": s15,
                                "name_fn_rva": name_fn,
                            }
                        )
                    continue

        if not NEWPM_NAME_RE.match(pname):
            continue

        if llvm9_mfp_tramp is None:
            mf_slots = [struct.unpack_from("<Q", elf.data, dr.offset + off + k * 8)[0] for k in range(1, 18)]
            if all(tx_lo <= v < tx_hi and (v & 3) == 0 for v in mf_slots):
                if pname not in seen_mf:
                    seen_mf.add(pname)
                    mf_passes.append(
                        {
                            "name": pname,
                            "patch_rva": dr.vaddr + off + 0x88,
                            "run_fn_rva": mf_slots[-1],
                            "name_fn_rva": name_fn,
                        }
                    )
                continue

        run_fn = struct.unpack_from("<Q", elf.data, dr.offset + off - 16)[0]
        if not (tx_lo <= run_fn < tx_hi) or (run_fn & 3) != 0:
            continue
        if pname not in seen_npm:
            seen_npm.add(pname)
            newpm_passes.append(
                {
                    "name": pname,
                    "patch_rva": dr.vaddr + off - 16,
                    "run_fn_rva": run_fn,
                    "name_fn_rva": name_fn,
                    "is_module": pname in NEWPM_MODULE_PASSES,
                }
            )

    return {
        "so_path": so_path,
        "build_id": elf.build_id(),
        "lir_passes": lir_passes,
        "newpm_passes": newpm_passes,
        "legacy_passes": legacy_passes,
        "mf_passes": mf_passes,
    }


def emit_cpp(recovered: Dict[str, Any], ddk_tag: str) -> str:
    lines = [
        f"// Auto-generated by tools/bringup/pass_recover.py for {ddk_tag} (build-id {recovered['build_id']})",
        "#pragma once",
        '#include "../ddk_profile.hpp"',
        "",
        "namespace mali_bionic::oracle {",
        "",
        f"static const DdkPassHookSpec kPassHooks_{ddk_tag}[] = {{",
    ]
    for p in recovered["lir_passes"]:
        lines.append(
            f'    {{"{p["name"]}", 0u, 0x{p["patch_rva"]:08x}ULL, {p["lir_kind"]}u}},'
        )
    for p in recovered["newpm_passes"]:
        kind = 2 if p["is_module"] else 3
        lines.append(
            f'    {{"{p["name"]}", {kind}u, 0x{p["patch_rva"]:08x}ULL, 0u}},'
        )
    for p in recovered.get("mf_passes", []):
        lines.append(
            f'    {{"{p["name"]}", 4u, 0x{p["patch_rva"]:08x}ULL, 0u}},'
        )
    for p in recovered.get("legacy_passes", []):
        lines.append(
            f'    {{"{p["name"]}", 5u, 0x{p["patch_rva"]:08x}ULL, 0u}},'
        )
    lines.append("};")
    lines.append(
        f"static constexpr size_t kPassHooks_{ddk_tag}_Count = sizeof(kPassHooks_{ddk_tag}) / sizeof(kPassHooks_{ddk_tag}[0]);"
    )
    lines.append("")
    lines.append("} // namespace mali_bionic::oracle")
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="Recover LIR and NewPM pass hook RVAs from stripped Mali DDKs.")
    ap.add_argument("so_path", help="Path to AArch64 libGLES_mali*.so")
    ap.add_argument("--json", action="store_true", help="Output structured JSON")
    ap.add_argument("--emit-cpp", metavar="DDK_TAG", help="Emit C++ header with DdkPassHookSpec table")
    args = ap.parse_args()

    rec = recover_passes(args.so_path)
    if args.json:
        print(json.dumps(rec, indent=2))
        return 0
    if args.emit_cpp:
        print(emit_cpp(rec, args.emit_cpp))
        return 0

    print(f"=== Pass Recovery: {rec['so_path']} (build-id {rec['build_id']}) ===")
    print(f"  LIR passes recovered   : {len(rec['lir_passes'])}")
    for p in rec["lir_passes"][:8]:
        print(f"    [LIR]   {p['name']:34s} patch_rva=0x{p['patch_rva']:08x} fn=0x{p['fn_rva']:08x}")
    if len(rec["lir_passes"]) > 8:
        print(f"    ... ({len(rec['lir_passes']) - 8} more)")
    print(f"  NewPM passes recovered : {len(rec['newpm_passes'])}")
    print(f"  LegacyPM passes recov. : {len(rec.get('legacy_passes', []))}")
    print(f"  MFP passes recovered   : {len(rec.get('mf_passes', []))}")
    print(f"  MF passes recovered    : {len(rec.get('mf_passes', []))}")
    for p in rec["newpm_passes"][:8]:
        print(f"    [NewPM] {p['name']:34s} patch_rva=0x{p['patch_rva']:08x} run=0x{p['run_fn_rva']:08x}")
    if len(rec["newpm_passes"]) > 8:
        print(f"    ... ({len(rec['newpm_passes']) - 8} more)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
