"""RTTI-free static vtable & function-pointer table extractor (Stage 2).

Uses .rela.dyn R_AARCH64_RELATIVE (plus __cxa_pure_virtual / __cxa_deleted_virtual
R_AARCH64_ABS64 slots) to cluster contiguous code-pointer runs in .data.rel.ro
and .data without needing .symtab or RTTI.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Dict, List, Set, Tuple

from .elf_reloc import ElfBinary

PURE_VIRTUAL_SYMS = frozenset({"__cxa_pure_virtual", "__cxa_deleted_virtual"})


@dataclass
class PointerTable:
    addr_point: int  # Exact VA referenced by ADRP+ADD (vptr for vtables, base for fn-ptr arrays)
    kind: str        # "vtable" or "fnptr_table"
    slots: List[int] = field(default_factory=list)  # Valid code RVAs in .text
    offset_to_top: int = 0


@dataclass
class TableIndex:
    vtables: Dict[int, PointerTable] = field(default_factory=dict)
    fnptr_tables: Dict[int, PointerTable] = field(default_factory=dict)
    total_code_relocs: int = 0


def _in_data_rel_ro_or_data(elf: ElfBinary, va: int) -> bool:
    for name in (".data.rel.ro", ".data.rel.ro.local", ".data"):
        sec = elf.sections.get(name)
        if sec and sec.addr <= va < sec.addr + sec.size:
            return True
    return False


def extract_tables(elf: ElfBinary) -> TableIndex:
    """Extract all Itanium vtables (V_all) and static fn-ptr arrays (T_fnptr)."""
    idx = TableIndex()

    # Collect (r_offset, target_rva_or_0_for_pure_virtual)
    entries: List[Tuple[int, int]] = []
    for r_off, tgt in elf.rel_relative.items():
        if (r_off & 7) != 0:
            continue
        if not _in_data_rel_ro_or_data(elf, r_off):
            continue
        if tgt in elf.func_starts or elf.is_exec_addr(tgt):
            entries.append((r_off, tgt))
    for r_off, (sname, _) in elf.rel_abs64.items():
        if (r_off & 7) != 0:
            continue
        if sname in PURE_VIRTUAL_SYMS and _in_data_rel_ro_or_data(elf, r_off):
            entries.append((r_off, 0))

    entries.sort(key=lambda x: x[0])
    idx.total_code_relocs = len(entries)
    if not entries:
        return idx

    # Pass A: Strict contiguous 8-byte runs -> classify Itanium vtables
    runs: List[List[Tuple[int, int]]] = []
    cur: List[Tuple[int, int]] = [entries[0]]
    for off, tgt in entries[1:]:
        if off == cur[-1][0] + 8:
            cur.append((off, tgt))
        else:
            runs.append(cur)
            cur = [(off, tgt)]
    runs.append(cur)

    vtable_run_offsets: Set[int] = set()
    for run in runs:
        start_va = run[0][0]
        w_m2 = elf.read_i64(start_va - 16)
        w_m1 = elf.read_u64(start_va - 8)
        slots = [t for _, t in run if t != 0]
        if not slots:
            continue
        # Itanium C++ ABI under -fno-rtti:
        #   [addr_point - 16] = offset_to_top (<= 0, multiple of 8, >= -4096)
        #   [addr_point -  8] = RTTI pointer (0 under -fno-rtti, or valid .data.rel.ro ptr)
        is_itanium_vtable = (
            w_m2 is not None
            and w_m1 is not None
            and -4096 <= w_m2 <= 0
            and (w_m2 % 8) == 0
            and (w_m1 == 0 or _in_data_rel_ro_or_data(elf, w_m1))
        )
        if is_itanium_vtable:
            idx.vtables[start_va] = PointerTable(
                addr_point=start_va,
                kind="vtable",
                slots=slots,
                offset_to_top=w_m2,
            )
            for off, _ in run:
                vtable_run_offsets.add(off)

    # Pass B: Remaining code-pointer runs (allowing up to 3 NULL-word gaps for sparse opcode tables)
    rem = [(off, tgt) for off, tgt in entries if off not in vtable_run_offsets and tgt != 0]
    if rem:
        sparse_runs: List[List[Tuple[int, int]]] = []
        scur: List[Tuple[int, int]] = [rem[0]]
        for off, tgt in rem[1:]:
            gap = off - scur[-1][0]
            if gap in (8, 16, 24, 32):
                # Ensure intermediate 8-byte words are NULL (0)
                all_zero = True
                for gva in range(scur[-1][0] + 8, off, 8):
                    if (elf.read_u64(gva) or 0) != 0:
                        all_zero = False
                        break
                if all_zero:
                    scur.append((off, tgt))
                    continue
            sparse_runs.append(scur)
            scur = [(off, tgt)]
        sparse_runs.append(scur)

        for srun in sparse_runs:
            if len(srun) >= 2:
                base_va = srun[0][0]
                slots = [t for _, t in srun]
                idx.fnptr_tables[base_va] = PointerTable(
                    addr_point=base_va,
                    kind="fnptr_table",
                    slots=slots,
                )

    return idx
