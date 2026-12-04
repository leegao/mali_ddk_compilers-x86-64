#!/usr/bin/env python3
"""Automated Mali DDK ELF/ABI probe and MaliDdkProfile generator.

Recovers exported cmpbe_v2_* entry points, internal mempool/MBS2 RVAs,
cmpbe context struct offsets (malloc, free, gpu_id, is_spirv), and
_essl_mempool_init return convention directly from an AArch64 libGLES_mali.so
without requiring debug symbols.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from typing import Any, Dict, List, Optional

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elf_aarch64 import (
    ElfAArch64Binary,
    decode_add_imm64,
    decode_adrp,
    decode_b,
    decode_bl,
    decode_cbz_cbnz32,
    decode_ldp_uoff64,
    decode_ldr_uoff32,
    decode_ldr_uoff64,
    decode_ldrb_uoff,
    decode_str_uoff64,
    decode_tbnz32,
)


def _extract_version_and_gpus(elf: ElfAArch64Binary) -> Dict[str, Any]:
    ro = elf.sections.get(".rodata")
    blob = elf.data[ro.offset : ro.offset + ro.size] if ro else elf.data
    ver_matches = sorted(set(m.decode("ascii") for m in re.findall(rb"r\d+p\d+-\d+[a-z0-9]+", blob)))
    gpu_matches = sorted(set(m.decode("ascii") for m in re.findall(rb"(?:Mali-G\d+[A-Z]*|Immortalis-G\d+)", blob)))
    vendor = "unknown"
    if b"vendor/mediatek/" in blob:
        vendor = "mediatek"
    elif b"google" in blob.lower() or b"pixel" in blob.lower():
        vendor = "google"
    return {"versions": ver_matches[:5], "gpus": gpu_matches, "vendor": vendor}


def _probe_deserialize_mbs2(elf: ElfAArch64Binary, fn_va: int, fn_size: int) -> Dict[str, Any]:
    """Recover ctx->malloc/free offsets, 5 internal RVAs, and mempool_init ABI."""
    res: Dict[str, Any] = {
        "rva_deserialize_MBS2_to_C": fn_va,
        "ctx_malloc_offset": None,
        "ctx_free_offset": None,
        "rva_mempool_tracker_init": None,
        "rva_mempool_init": None,
        "rva_mempool_alloc": None,
        "rva_chunk_stream_init_for_read": None,
        "rva_chunk_read_MBS2": None,
        "mempool_init_ok_val": None,
        "warnings": [],
    }
    scan_len = max(fn_size, 0x160)
    bl_targets: List[tuple[int, int]] = []
    adrp_pages: Dict[int, int] = {}

    for off in range(0, scan_len, 4):
        pc = fn_va + off
        w = elf.read_u32(pc)
        if w is None:
            break

        # Recover ctx->malloc / ctx->free from first `ldp x1, x2, [x0, #off]`
        if res["ctx_malloc_offset"] is None:
            ldp = decode_ldp_uoff64(w)
            if ldp and ldp[0] == 1 and ldp[1] == 2 and ldp[2] == 0 and 0x40 <= ldp[3] <= 0x100:
                res["ctx_malloc_offset"] = ldp[3]
                res["ctx_free_offset"] = ldp[3] + 8

        adrp = decode_adrp(pc, w)
        if adrp:
            adrp_pages[adrp[0]] = adrp[1]

        add64 = decode_add_imm64(w)
        if add64 and add64[0] == 1 and add64[1] == 1 and 1 in adrp_pages:
            # `adrp x1, page; add x1, x1, #lo` just before cmpbe_chunk_stream_init_for_read
            cand = adrp_pages[1] + add64[2]
            if res["rva_mempool_alloc"] is None:
                res["rva_mempool_alloc"] = cand

        ldr64 = decode_ldr_uoff64(w)
        if ldr64 and ldr64[0] == 1 and ldr64[1] == 1 and 1 in adrp_pages:
            # PIC GOT load: `adrp x1, got_page; ldr x1, [x1, #got_off]` (e.g. r32p1-jm)
            got_va = adrp_pages[1] + ldr64[2]
            got_val = elf.read_u64(got_va)
            if got_val and res["rva_mempool_alloc"] is None:
                res["rva_mempool_alloc"] = got_val

        bl = decode_bl(pc, w)
        if bl is not None:
            bl_targets.append((pc, bl))
            # The 2nd BL is _essl_mempool_init; inspect the very next instruction for cbz/cbnz w0
            if len(bl_targets) == 2:
                next_w = elf.read_u32(pc + 4)
                if next_w is not None:
                    cb = decode_cbz_cbnz32(pc + 4, next_w)
                    if cb and cb[1] == 0:
                        # cbz w0 -> error => w0 == 1 means success (bool); cbnz w0 -> error => 0 means success
                        res["mempool_init_ok_val"] = 0 if cb[0] else 1

    if len(bl_targets) >= 4:
        res["rva_mempool_tracker_init"] = bl_targets[0][1]
        res["rva_mempool_init"] = bl_targets[1][1]
        res["rva_chunk_stream_init_for_read"] = bl_targets[2][1]
        res["rva_chunk_read_MBS2"] = bl_targets[3][1]
    else:
        res["warnings"].append(
            f"Expected >=4 BL calls in cmpbe_v2_deserialize_MBS2_to_C, found {len(bl_targets)}"
        )

    # Sanity-check cmpbe_chunk_stream_init_for_read: tiny leaf function (< 0x40 bytes, ends in RET)
    sinit = res["rva_chunk_stream_init_for_read"]
    if sinit is not None:
        has_ret = any(elf.read_u32(sinit + i * 4) == 0xD65F03C0 for i in range(12))
        if not has_ret:
            res["warnings"].append(f"rva_chunk_stream_init_for_read=0x{sinit:x} does not look like a leaf function")

    return res


def _probe_compile_multiple(elf: ElfAArch64Binary, fn_va: int, fn_size: int) -> Dict[str, Any]:
    """Recover ctx_gpu_id_offset and ctx_spirv_flag_offset from cmpbe_v2_compile_multiple_shaders."""
    res: Dict[str, Any] = {
        "rva_compile_multiple_shaders": fn_va,
        "ctx_gpu_id_offset": None,
        "ctx_spirv_flag_offset": None,
        "compile_out_results_stack_offset": None,
        "ctx_reg": None,
        "warnings": [],
    }
    scan_len = min(max(fn_size, 0x1000), 0x3000)

    # Step 1: Prologue scan for `mov x_ctx, x0` (0xaa0003e0 | rd) and `ldr w1, [x0, #gpu_id_off]`
    ctx_regs = set()
    frame_sz = 0
    fp_frame_sz = 0
    sp_loads: Dict[int, int] = {}
    for off in range(0, min(scan_len, 0x240), 4):
        w = elf.read_u32(fn_va + off)
        if w is None:
            break
        # Pre-index STP to SP: stp xt, xt2, [sp, #-imm]! (0xa98003e0..0xa9bf03ff, rn==31)
        if (w & 0xFFC003E0) == 0xA98003E0:
            imm7 = (w >> 15) & 0x7F
            if imm7 & 0x40:
                imm7 -= 0x80
            if imm7 < 0:
                frame_sz += (-imm7) * 8
        # SUB sp, sp, #imm12 (0xd10003ff mask 0xff8003ff)
        if (w & 0xFF8003FF) == 0xD10003FF:
            imm12 = (w >> 10) & 0xFFF
            if (w >> 22) & 1:
                imm12 <<= 12
            frame_sz += imm12
        # Record fp_frame_sz when `mov x29, sp` (`add x29, sp, #0` = 0x910003fd) sets up FP
        if w == 0x910003FD:
            fp_frame_sz = frame_sz
        # Track `ldr xt, [sp, #imm]` or `ldr xt, [x29, #imm]` for caller stack args
        ldr64 = decode_ldr_uoff64(w)
        if ldr64 and ldr64[1] == 31 and frame_sz > 0 and ldr64[2] >= frame_sz:
            sp_loads[ldr64[0]] = ldr64[2] - frame_sz
        elif ldr64 and ldr64[1] == 29 and fp_frame_sz > 0 and ldr64[2] >= fp_frame_sz:
            sp_loads[ldr64[0]] = ldr64[2] - fp_frame_sz
        # Track `ldp xt1, xt2, [x29/sp, #imm]` (64-bit signed offset LDP: (w & 0xFFC00000) == 0xA9400000)
        if (w & 0xFFC00000) == 0xA9400000:
            rn = (w >> 5) & 0x1F
            imm7 = (w >> 15) & 0x7F
            if imm7 & 0x40:
                imm7 -= 0x80
            off_b = imm7 * 8
            rt1 = w & 0x1F
            rt2 = (w >> 10) & 0x1F
            if rn == 29 and fp_frame_sz > 0 and off_b >= fp_frame_sz:
                sp_loads[rt1] = off_b - fp_frame_sz
                sp_loads[rt2] = off_b + 8 - fp_frame_sz
            elif rn == 31 and frame_sz > 0 and off_b >= frame_sz:
                sp_loads[rt1] = off_b - frame_sz
                sp_loads[rt2] = off_b + 8 - frame_sz
        # `str xzr, [xn]` (0xf900001f mask 0xfffffc1f) zeros *out_results
        if (w & 0xFFFFFC1F) == 0xF900001F:
            rn = (w >> 5) & 0x1F
            if rn in sp_loads and res["compile_out_results_stack_offset"] is None:
                res["compile_out_results_stack_offset"] = sp_loads[rn]
        if (w & 0xFFFFFFE0) == 0xAA0003E0:
            rd = w & 0x1F
            if rd >= 19:
                ctx_regs.add(rd)
        ldr32 = decode_ldr_uoff32(w)
        if ldr32 and ldr32[0] == 1 and ldr32[1] == 0 and 0x70 <= ldr32[2] <= 0x100:
            if res["ctx_gpu_id_offset"] is None:
                res["ctx_gpu_id_offset"] = ldr32[2]

    if ctx_regs:
        res["ctx_reg"] = sorted(ctx_regs)[0]

    # Fallback for frame-pointerless functions (e.g. r32p1-jm) where stack args are loaded
    # directly at [sp, #frame_sz + 0] and [sp, #frame_sz + 8/16]:
    if res["compile_out_results_stack_offset"] is None and sp_loads:
        stack_offs = sorted(set(v for v in sp_loads.values() if v in (0x08, 0x10)))
        if stack_offs:
            res["compile_out_results_stack_offset"] = stack_offs[-1]

    # Fallback for ctx_gpu_id_offset: scan body for `ldr wN, [x_ctx, #off]` paired with
    # `ldrh wM, [x_ctx, #off+4]` (or any 32-bit load in 0x70..0x100 from saved ctx_reg).
    if res["ctx_gpu_id_offset"] is None and ctx_regs:
        for off in range(0, scan_len, 4):
            w = elf.read_u32(fn_va + off)
            if w is None:
                break
            ldr32 = decode_ldr_uoff32(w)
            if ldr32 and ldr32[1] in ctx_regs and 0x70 <= ldr32[2] <= 0x100:
                res["ctx_gpu_id_offset"] = ldr32[2]
                break

    # Step 2: Structural idiom for ctx->is_spirv across r38p1..r54p3:
    #   ldrb w8, [x_ctx, #spirv_off]
    #   cbnz w8, target
    #   ...
    # target:
    #   ldr  x8, [x_mod, #120]
    #   str  x_ctx, [x8, #10xx]
    for off in range(0, scan_len - 8, 4):
        pc = fn_va + off
        w0 = elf.read_u32(pc)
        w1 = elf.read_u32(pc + 4)
        if w0 is None or w1 is None:
            break
        ldrb = decode_ldrb_uoff(w0)
        if not ldrb:
            continue
        rt, rn, byte_off = ldrb
        if not (0xA0 <= byte_off <= 0x110):
            continue
        cb = decode_cbz_cbnz32(pc + 4, w1)
        tb = decode_tbnz32(pc + 4, w1)
        if cb and cb[0] and cb[1] == rt:
            target_va = cb[2]
        elif tb and tb[0] == rt and tb[1] == 0:
            target_va = tb[2]
        else:
            continue
        t0 = elf.read_u32(target_va)
        t1 = elf.read_u32(target_va + 4)
        t2 = elf.read_u32(target_va + 8)
        if t0 is None or t1 is None:
            continue
        ldr64 = decode_ldr_uoff64(t0)
        str64 = decode_str_uoff64(t1)
        matched = bool(
            ldr64
            and str64
            and ldr64[2] == 120
            and str64[1] == ldr64[0]
            and str64[0] == rn
            and 900 <= str64[2] <= 1200
        )
        if not matched and ldr64 and ldr64[2] == 120 and t2 is not None:
            reload64 = decode_ldr_uoff64(t1)
            str64_2 = decode_str_uoff64(t2)
            if (
                reload64
                and reload64[1] == 31
                and str64_2
                and str64_2[1] == ldr64[0]
                and str64_2[0] == reload64[0]
                and 900 <= str64_2[2] <= 1200
            ):
                matched = True
        if matched:
            res["ctx_spirv_flag_offset"] = byte_off
            res["ctx_reg"] = rn
            break

    if res["ctx_gpu_id_offset"] is None:
        res["warnings"].append("Could not automatically recover ctx_gpu_id_offset")
    if res["ctx_spirv_flag_offset"] is None:
        res["warnings"].append("Could not automatically recover ctx_spirv_flag_offset")

    return res



def _probe_default_gpu_id(elf: ElfAArch64Binary, init_opt_rva: int, tail_target: Optional[int]) -> Optional[int]:
    """Recover default fallback gpu_id from _essl_init_compiler_options (`cmp w1, #0; mov/movk w8, #gpu_id`)."""
    fn = tail_target if tail_target else init_opt_rva
    if not fn:
        return None
    if not tail_target:
        for off in range(0, 24, 4):
            w = elf.read_u32(fn + off)
            if w is None:
                break
            if (w & 0xFC000000) == 0x94000000:
                imm26 = w & 0x3FFFFFF
                if imm26 & 0x2000000:
                    imm26 -= 0x4000000
                fn = fn + off + imm26 * 4
                break
    regs: Dict[int, int] = {}
    saw_cmp_w1_0 = False
    for off in range(0, 0x80, 4):
        w = elf.read_u32(fn + off)
        if w is None:
            break
        if w == 0x7100003F:  # cmp w1, #0
            saw_cmp_w1_0 = True
        # movz wRd, #imm16, lsl #shift
        if (w & 0xFF800000) == 0x52800000:
            rd = w & 0x1F
            imm16 = (w >> 5) & 0xFFFF
            hw = (w >> 21) & 3
            regs[rd] = imm16 << (hw * 16)
        # movk wRd, #imm16, lsl #shift
        elif (w & 0xFF800000) == 0x72800000:
            rd = w & 0x1F
            imm16 = (w >> 5) & 0xFFFF
            hw = (w >> 21) & 3
            cur = regs.get(rd, 0) & ~(0xFFFF << (hw * 16))
            regs[rd] = cur | (imm16 << (hw * 16))
            if saw_cmp_w1_0 and rd == 8 and (regs[rd] >> 16) >= 0x0B:
                return regs[rd]
    return None


def _infer_chunks_version(versions: List[str]) -> int:
    for v in versions:
        m = re.match(r"r(\d+)p", v)
        if m:
            major = int(m.group(1))
            if major <= 32:
                return 32
            if major <= 38:
                return 38
            if major <= 44:
                return 44
            if major <= 49:
                return 49
            return 54
    return 54


def probe_ddk(so_path: str) -> Dict[str, Any]:
    elf = ElfAArch64Binary(so_path)
    meta = _extract_version_and_gpus(elf)

    exports = {}
    for sym in (
        "cmpbe_v2_compile_single_shader",
        "cmpbe_v2_compile_multiple_shaders",
        "cmpbe_v2_init_options",
        "cmpbe_v2_set_option_value",
        "cmpbe_v2_free_compilation_result",
        "cmpbe_v2_deserialize_MBS2_to_C",
    ):
        if sym in elf.dynsyms:
            va, sz = elf.dynsyms[sym]
            # Resolve 4-byte tail-jump wrappers (init_options / set_option_value)
            target = None
            if sz == 4:
                w = elf.read_u32(va)
                if w is not None:
                    target = decode_b(va, w)
            exports[sym] = {"rva": va, "size": sz, "tail_target": target}

    text = elf.sections.get(".text")
    bss = elf.sections.get(".bss")
    plt = elf.sections.get(".rela.plt")

    deser_info = {}
    if "cmpbe_v2_deserialize_MBS2_to_C" in exports:
        e = exports["cmpbe_v2_deserialize_MBS2_to_C"]
        deser_info = _probe_deserialize_mbs2(elf, e["rva"], e["size"])

    comp_info = {}
    if "cmpbe_v2_compile_multiple_shaders" in exports:
        e = exports["cmpbe_v2_compile_multiple_shaders"]
        comp_info = _probe_compile_multiple(elf, e["rva"], e["size"])

    warnings = list(deser_info.get("warnings", [])) + list(comp_info.get("warnings", []))
    if "cmpbe_v2_deserialize_MBS2_to_C" not in exports:
        warnings.append("Missing exported cmpbe_v2_deserialize_MBS2_to_C")
    if "cmpbe_v2_compile_multiple_shaders" not in exports:
        warnings.append("Missing exported cmpbe_v2_compile_multiple_shaders")

    return {
        "so_path": so_path,
        "file_size": len(elf.data),
        "build_id": elf.build_id(),
        "stripped": elf.is_stripped(),
        "vendor": meta["vendor"],
        "versions": meta["versions"],
        "gpus": meta["gpus"],
        "sections": {
            "text_start": text.vaddr if text else 0,
            "text_end": (text.vaddr + text.size) if text else 0,
            "bss_start": bss.vaddr if bss else 0,
            "bss_end": (bss.vaddr + bss.size) if bss else 0,
            "plt_count": (plt.size // plt.entsize) if (plt and plt.entsize) else 0,
        },
        "exports": exports,
        "default_gpu_id": _probe_default_gpu_id(
            elf,
            exports["cmpbe_v2_init_options"]["rva"],
            exports["cmpbe_v2_init_options"]["tail_target"],
        ) if "cmpbe_v2_init_options" in exports else None,
        "cmpbe_chunks_version": _infer_chunks_version(meta["versions"]),
        "abi": {
            "ctx_malloc_offset": deser_info.get("ctx_malloc_offset"),
            "ctx_free_offset": deser_info.get("ctx_free_offset"),
            "ctx_gpu_id_offset": comp_info.get("ctx_gpu_id_offset"),
            "ctx_spirv_flag_offset": comp_info.get("ctx_spirv_flag_offset"),
            "compile_out_results_stack_offset": comp_info.get("compile_out_results_stack_offset"),
            "mempool_init_ok_val": deser_info.get("mempool_init_ok_val"),
            "rva_mempool_tracker_init": deser_info.get("rva_mempool_tracker_init"),
            "rva_mempool_init": deser_info.get("rva_mempool_init"),
            "rva_mempool_alloc": deser_info.get("rva_mempool_alloc"),
            "rva_chunk_stream_init_for_read": deser_info.get("rva_chunk_stream_init_for_read"),
            "rva_chunk_read_MBS2": deser_info.get("rva_chunk_read_MBS2"),
        },
        "warnings": warnings,
    }


def _hex(v: Optional[int]) -> str:
    return f"0x{v:08x}" if v is not None else "MISSING"


def emit_profile_cpp(info: Dict[str, Any], ddk_tag: str, default_so_rel: str) -> str:
    abi = info["abi"]
    bid_short = info["build_id"][:8]
    return f"""#include "../ddk_profile.hpp"

namespace mali_bionic::oracle {{

const MaliDdkProfile& get_ddk_profile() {{
    static const MaliDdkProfile kProfile = {{
        /*ddk_tag=*/"{ddk_tag}",
        /*build_id_short=*/"{bid_short}",
        /*oracle_name=*/"panthor_{ddk_tag}_oracle",
        /*default_so_path=*/"{default_so_rel}",
        /*image_base=*/0x400000000ULL,
        /*default_gpu_id=*/0x1c0000U,
        /*ctx_malloc_offset=*/0x{abi["ctx_malloc_offset"]:x}U,
        /*ctx_free_offset=*/0x{abi["ctx_free_offset"]:x}U,
        /*ctx_gpu_id_offset=*/0x{abi["ctx_gpu_id_offset"]:x}U,
        /*ctx_spirv_flag_offset=*/0x{abi["ctx_spirv_flag_offset"]:x}U,
        /*compile_out_results_stack_offset=*/0x{abi["compile_out_results_stack_offset"]:x}U,
        /*rva_ctx_malloc=*/0ULL, // Routed via kSynthCtxMallocVA -> guest_heap_alloc
        /*rva_ctx_free=*/0ULL,   // Routed via kSynthCtxFreeVA   -> guest_heap_free
        // Auto-recovered by tools/bringup/ddk_probe.py from cmpbe_v2_deserialize_MBS2_to_C
        /*rva_mempool_tracker_init=*/0x{abi["rva_mempool_tracker_init"]:08x}ULL,
        /*rva_mempool_init=*/0x{abi["rva_mempool_init"]:08x}ULL,
        /*rva_mempool_alloc=*/0x{abi["rva_mempool_alloc"]:08x}ULL,
        /*rva_chunk_stream_init_for_read=*/0x{abi["rva_chunk_stream_init_for_read"]:08x}ULL,
        /*rva_chunk_read_MBS2=*/0x{abi["rva_chunk_read_MBS2"]:08x}ULL,
        /*mempool_init_ok_val=*/{abi["mempool_init_ok_val"]},
        /*has_debug_symbols=*/{"false" if info["stripped"] else "true"},
        /*has_pass_hooks=*/true,
        /*has_r54p3_icd_bss_init=*/false,
        /*enable_5th_gen_hw_bits=*/true,
        /*aot_seeds_path=*/"build/aot_gen_{ddk_tag}/aot_seeds_{ddk_tag}.txt",
        /*unhandled_jit_path=*/"build/aot_gen_{ddk_tag}/unhandled_jit_{ddk_tag}.txt",
    }};
    return kProfile;
}}

}} // namespace mali_bionic::oracle
"""


def main() -> int:
    ap = argparse.ArgumentParser(description="Probe a Mali libGLES_mali.so and recover cmpbe ABI/RVAs.")
    ap.add_argument("so_path", help="Path to AArch64 libGLES_mali*.so")
    ap.add_argument("--json", action="store_true", help="Output structured JSON")
    ap.add_argument("--emit-profile", metavar="DDK_TAG", help="Emit C++ MaliDdkProfile source")
    ap.add_argument("--default-so", default="", help="Relative default_so_path for --emit-profile")
    args = ap.parse_args()

    info = probe_ddk(args.so_path)
    if args.json:
        print(json.dumps(info, indent=2))
        return 0 if not info["warnings"] else 2

    if args.emit_profile:
        so_rel = args.default_so or os.path.join("ddk", os.path.basename(args.so_path))
        print(emit_profile_cpp(info, args.emit_profile, so_rel))
        return 0 if not info["warnings"] else 2

    abi = info["abi"]
    sec = info["sections"]
    print(f"=== Mali DDK Probe: {info['so_path']} ===")
    print(f"  Build ID      : {info['build_id']} ({'STRIPPED' if info['stripped'] else 'SYMBOLICATED'})")
    print(f"  Vendor / Ver  : {info['vendor']} / {', '.join(info['versions']) or 'unknown'}")
    print(f"  .text / .bss  : 0x{sec['text_start']:x}..0x{sec['text_end']:x} / 0x{sec['bss_start']:x}..0x{sec['bss_end']:x}")
    print(f"  PLT slots     : {sec['plt_count']}")
    print(f"  GPUs ({len(info['gpus']):2d})     : {', '.join(info['gpus'][:12])}")
    print("  Recovered cmpbe ctx offsets:")
    print(f"    ctx_malloc_offset     = {_hex(abi['ctx_malloc_offset'])}")
    print(f"    ctx_free_offset       = {_hex(abi['ctx_free_offset'])}")
    print(f"    ctx_gpu_id_offset     = {_hex(abi['ctx_gpu_id_offset'])}")
    print(f"    ctx_spirv_flag_offset = {_hex(abi['ctx_spirv_flag_offset'])}")
    print(f"    out_results_stack_off = {_hex(abi['compile_out_results_stack_offset'])}")
    print(f"    mempool_init_ok_val   = {abi['mempool_init_ok_val']}")
    print("  Recovered internal RVAs:")
    print(f"    rva_mempool_tracker_init       = {_hex(abi['rva_mempool_tracker_init'])}")
    print(f"    rva_mempool_init               = {_hex(abi['rva_mempool_init'])}")
    print(f"    rva_mempool_alloc              = {_hex(abi['rva_mempool_alloc'])}")
    print(f"    rva_chunk_stream_init_for_read = {_hex(abi['rva_chunk_stream_init_for_read'])}")
    print(f"    rva_chunk_read_MBS2            = {_hex(abi['rva_chunk_read_MBS2'])}")
    if info["warnings"]:
        print("  WARNINGS:")
        for w in info["warnings"]:
            print(f"    - {w}")
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
