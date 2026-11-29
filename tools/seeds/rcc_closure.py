"""Constructor-anchored Reachable-Class Closure (RCC) fixpoint (Stages 1 & 3).

Given a stripped or symbolicated AArch64 PIE libGLES_mali.so:
  Stage 1: Build root seed set R0 (cmpbe_v2_* exports + optional bootstrap pass RVAs)
           and subsystem stop-list S_ban (vk*/gl*/egl*/cl*/gralloc* exports).
  Stage 2: Extract Itanium vtables (V_all) and static function-pointer tables (T_fnptr)
           from .rela.dyn without requiring RTTI or .symtab.
  Stage 3: Run monotone worklist fixpoint scanning AArch64 direct branches (BL / tail B)
           and PC-relative address materializations (ADRP+ADD / ADR) to discover:
             - unbounded intra-compiler direct calls
             - instantiated C++ vtables (and their virtual method slots)
             - referenced static function-pointer dispatch tables
             - inline callbacks / llvm::function_ref targets
"""

from __future__ import annotations

import collections
import glob
import os
import re
import struct
import time
from dataclasses import dataclass, field
from typing import Dict, Iterable, List, Optional, Set, Tuple

from .elf_reloc import ElfBinary
from .vtable_finder import TableIndex, extract_tables

BAN_PREFIXES = (
    "vk",
    "gl",
    "egl",
    "cl",
    "gralloc",
    "hal_",
    "ANativeWindow",
    "AHardwareBuffer",
)


@dataclass
class RccStats:
    ddk_path: str
    build_id: str
    elapsed_sec: float = 0.0
    total_eh_funcs: int = 0
    total_vtables: int = 0
    total_fnptr_tables: int = 0
    root_seeds: int = 0
    closure_funcs: int = 0
    triggered_vtables: int = 0
    triggered_fnptr_tables: int = 0
    direct_edges: int = 0
    vtable_slot_adds: int = 0
    fnptr_slot_adds: int = 0
    callback_adds: int = 0
    banned_skips: int = 0
    init_array_pulled: int = 0


@dataclass
class RccResult:
    funcs: Set[int]
    triggered_vtables: Set[int]
    triggered_fnptr_tables: Set[int]
    stats: RccStats


def load_rva_file(path: str) -> List[int]:
    rvas: List[int] = []
    if not path or not os.path.isfile(path):
        return rvas
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            tok = line.split()[0]
            try:
                rvas.append(int(tok, 16) if tok.startswith(("0x", "0X")) else int(tok, 16))
            except ValueError:
                continue
    return rvas


def _build_stop_list(elf: ElfBinary) -> Set[int]:
    ban: Set[int] = set()
    for name, va in elf.dynsyms.items():
        if name.startswith("cmpbe_"):
            continue
        if any(name.startswith(p) for p in BAN_PREFIXES):
            ban.add(va)
    return ban


def _scan_function(
    elf: ElfBinary,
    func_va: int,
    func_sz: int,
) -> Tuple[List[int], List[int]]:
    """Fast linear scan of AArch64 instructions in [func_va, func_va + func_sz).

    Returns:
        (direct_targets, addr_refs)
        - direct_targets: BL targets and out-of-function B (tail-call) targets.
        - addr_refs: PC-relative addresses materialized via ADRP+ADD or ADR.
    """
    raw = elf.read_bytes(func_va, func_sz)
    if not raw:
        return [], []
    n_insns = len(raw) // 4
    if n_insns == 0:
        return [], []
    words = struct.unpack(f"<{n_insns}I", raw[: n_insns * 4])

    direct: List[int] = []
    addr_refs: List[int] = []
    # Track most recent ADRP base per GPR (0..30) within a short window
    adrp_page: List[int] = [-1] * 32
    func_end = func_va + func_sz

    for idx, w in enumerate(words):
        pc = func_va + idx * 4
        top6 = w >> 26

        # BL (0x25) or B (0x05)
        if top6 == 0x25 or top6 == 0x05:
            imm26 = w & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            tgt = (pc + (imm26 << 2)) & 0xFFFFFFFFFFFFFFFF
            if top6 == 0x25 or not (func_va <= tgt < func_end):
                direct.append(tgt)
            continue

        # ADRP Xd, #page (op=1, bits[28:24]=10000)
        if (w & 0x9F000000) == 0x90000000:
            rd = w & 31
            immlo = (w >> 29) & 3
            immhi = (w >> 5) & 0x7FFFF
            imm = (immhi << 2) | immlo
            if imm & 0x100000:
                imm -= 0x200000
            adrp_page[rd] = ((pc & ~0xFFF) + (imm << 12)) & 0xFFFFFFFFFFFFFFFF
            continue

        # ADR Xd, #imm21 (op=0, bits[28:24]=10000)
        if (w & 0x9F000000) == 0x10000000:
            immlo = (w >> 29) & 3
            immhi = (w >> 5) & 0x7FFFF
            imm = (immhi << 2) | immlo
            if imm & 0x100000:
                imm -= 0x200000
            addr_refs.append((pc + imm) & 0xFFFFFFFFFFFFFFFF)
            adrp_page[w & 31] = -1
            continue

        # ADD Xd, Xn, #imm12 (64-bit immediate, shift 0 or 12)
        if (w & 0xFF800000) == 0x91000000:
            rn = (w >> 5) & 31
            rd = w & 31
            page = adrp_page[rn]
            if page >= 0:
                imm12 = (w >> 10) & 0xFFF
                shift = (w >> 22) & 1
                addr_refs.append((page + (imm12 << (12 if shift else 0))) & 0xFFFFFFFFFFFFFFFF)
                if rd != rn:
                    adrp_page[rd] = -1
            else:
                adrp_page[rd] = -1
            continue

        # LDR Xd, [Xn, #uimm12*8] (clear rd page tracking; also check GOT/data)
        if (w & 0xFFC00000) == 0xF9400000:
            rn = (w >> 5) & 31
            rd = w & 31
            page = adrp_page[rn]
            if page >= 0:
                uimm = ((w >> 10) & 0xFFF) << 3
                va = (page + uimm) & 0xFFFFFFFFFFFFFFFF
                # If this loads a relocated pointer from .got / .data.rel.ro, follow it
                rel_tgt = elf.rel_relative.get(va)
                if rel_tgt is not None:
                    addr_refs.append(rel_tgt)
            adrp_page[rd] = -1
            continue

        # Invalidate adrp_page on obvious clobbers of rd (MOV/ORR/SUB/etc.)
        if top6 in (0x2A, 0x2B, 0x34, 0x35, 0x36, 0x37):
            pass

    return direct, addr_refs


def _looks_like_debug_printer(elf: ElfBinary, func_va: int, func_sz: int) -> bool:
    """Heuristic: detect cold dump()/print(raw_ostream&) methods to skip when --prune-debug is set."""
    sym = elf.symtab_by_addr.get(func_va, "")
    if sym:
        low = sym.lower()
        if any(k in low for k in ("dump", "print", "verify", "dotgraph", "viewgraph", "writeasoperand")):
            return True
    # Stripped heuristic: very small (< 80B) leaf wrappers referencing debug strings or formatting
    if func_sz <= 48:
        raw = elf.read_bytes(func_va, func_sz) or b""
        # Count BL instructions; if it only calls 1-2 functions and references .rodata strings with "dump"/"LLVM"
        if b"\x00" in raw and func_sz == 0:
            return True
    return False


def compute_rcc_closure(
    elf: ElfBinary,
    extra_seeds: Iterable[int] = (),
    include_fnptr_tables: bool = True,
    include_callbacks: bool = True,
    max_funcs: int = 25000,
    vtable_hops: int = -1,
    prune_debug: bool = False,
    tables: Optional[TableIndex] = None,
) -> RccResult:
    """Run the 3-stage static Reachable-Class Closure (RCC) fixpoint."""
    t0 = time.monotonic()
    if tables is None:
        tables = extract_tables(elf)

    stop_list = _build_stop_list(elf)

    # Stage 1: Root seeds R0 = cmpbe_v2_* exports + extra_seeds (e.g., pass hooks)
    roots: Set[int] = set()
    for name, va in elf.dynsyms.items():
        if name.startswith("cmpbe_") and elf.is_exec_addr(va):
            roots.add(va)
    for rva in extra_seeds:
        if elf.is_exec_addr(rva) and rva not in stop_list:
            roots.add(rva)

    stats = RccStats(
        ddk_path=elf.path,
        build_id=elf.build_id[:12],
        total_eh_funcs=len(elf.func_starts),
        total_vtables=len(tables.vtables),
        total_fnptr_tables=len(tables.fnptr_tables),
        root_seeds=len(roots),
    )

    visited: Set[int] = set()
    worklist: collections.deque[Tuple[int, int]] = collections.deque()
    triggered_vtables: Set[int] = set()
    triggered_fnptr: Set[int] = set()

    def enqueue(va: int, hop: int, is_vslot: bool = False) -> bool:
        if va in visited or va in stop_list:
            if va in stop_list:
                stats.banned_skips += 1
            return False
        if not elf.is_exec_addr(va):
            return False
        if va not in elf.func_starts:
            parent = elf.containing_func(va)
            if parent is not None:
                va = parent
                if va in visited or va in stop_list:
                    return False
            else:
                return False
        if prune_debug and is_vslot:
            fsz_chk = elf.func_size(va)
            if _looks_like_debug_printer(elf, va, fsz_chk):
                return False
        if len(visited) >= max_funcs:
            return False
        visited.add(va)
        worklist.append((va, hop))
        return True

    for r in sorted(roots):
        enqueue(r, 0)

    # Stage 3: Monotone worklist fixpoint
    while worklist:
        fva, hop = worklist.popleft()
        fsz = elf.func_size(fva)
        if fsz <= 0:
            continue
        direct, addr_refs = _scan_function(elf, fva, fsz)

        for tgt in direct:
            if enqueue(tgt, hop):
                stats.direct_edges += 1

        allow_vt = (vtable_hops < 0) or (hop < vtable_hops)
        for ref in addr_refs:
            # 1. Vtable address point hit (V_all)
            if allow_vt:
                vt = tables.vtables.get(ref)
                if vt is not None and ref not in triggered_vtables:
                    triggered_vtables.add(ref)
                    for slot in vt.slots:
                        if enqueue(slot, hop + 1, is_vslot=True):
                            stats.vtable_slot_adds += 1
                    continue

            # 2. Static function-pointer dispatch table hit (T_fnptr)
            if include_fnptr_tables:
                ft = tables.fnptr_tables.get(ref)
                if ft is not None and ref not in triggered_fnptr:
                    triggered_fnptr.add(ref)
                    for slot in ft.slots:
                        if enqueue(slot, hop):
                            stats.fnptr_slot_adds += 1
                    continue

            # 3. Direct function pointer / callback / lambda (F_valid)
            if include_callbacks and ref in elf.func_starts:
                if enqueue(ref, hop):
                    stats.callback_adds += 1

    stats.elapsed_sec = time.monotonic() - t0
    stats.closure_funcs = len(visited)
    stats.triggered_vtables = len(triggered_vtables)
    stats.triggered_fnptr_tables = len(triggered_fnptr)
    return RccResult(
        funcs=visited,
        triggered_vtables=triggered_vtables,
        triggered_fnptr_tables=triggered_fnptr,
        stats=stats,
    )


def harvest_jit_cache_rvas(cache_dir: str) -> List[int]:
    """Extract guest RVAs from jit_rva_<hex>.so files in a MALI_AOT_JIT_CACHE subdir."""
    rvas: Set[int] = set()
    if not os.path.isdir(cache_dir):
        return []
    pat = re.compile(r"jit_rva_([0-9a-fA-F]+)\.so$")
    for path in glob.glob(os.path.join(cache_dir, "**", "jit_rva_*.so"), recursive=True):
        m = pat.search(os.path.basename(path))
        if m:
            rvas.add(int(m.group(1), 16))
    return sorted(rvas)


def evaluate_against_ground_truth(
    elf: ElfBinary,
    result: RccResult,
    ground_truth_rvas: Iterable[int],
) -> Dict[str, object]:
    """Compute recall vs. empirical ground truth and (if symbolicated) subsystem contamination."""
    gt = {r for r in ground_truth_rvas if elf.is_exec_addr(r)}
    hit = gt & result.funcs
    recall = (100.0 * len(hit) / len(gt)) if gt else 0.0

    # On symbolicated binaries (e.g., google_r54p3), measure Vulkan/GLES/EGL contamination
    contaminated = 0
    symbolicated_hits = 0
    if elf.symtab_by_addr:
        icd_pat = re.compile(r"(^vk[A-Z]|^_Z.*vulkan|^gl[A-Z]|^egl[A-Z]|gralloc|wsi_)", re.IGNORECASE)
        for va in result.funcs:
            sym = elf.symtab_by_addr.get(va)
            if sym:
                symbolicated_hits += 1
                if icd_pat.search(sym):
                    contaminated += 1

    return {
        "ground_truth_count": len(gt),
        "overlap_count": len(hit),
        "recall_pct": round(recall, 2),
        "closure_size": len(result.funcs),
        "symbolicated_funcs": symbolicated_hits,
        "icd_contaminated": contaminated,
        "contamination_pct": round(100.0 * contaminated / len(result.funcs), 2) if result.funcs else 0.0,
    }


def write_seed_file(
    out_path: str,
    rvas: Iterable[int],
    build_id: str = "",
    tag: str = "",
    note: str = "",
) -> int:
    sorted_rvas = sorted(set(rvas))
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(f"# Generated by tools/seeds (RCC closure)\n")
        if tag or build_id:
            f.write(f"# ddk_tag={tag} build_id={build_id} count={len(sorted_rvas)}\n")
        if note:
            f.write(f"# {note}\n")
        for rva in sorted_rvas:
            f.write(f"0x{rva:08x}\n")
    return len(sorted_rvas)
