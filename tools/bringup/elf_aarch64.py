"""Pure-Python ELF64 and AArch64 instruction decoding helpers for Mali DDK bringup."""

from __future__ import annotations

import struct
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple


@dataclass(frozen=True)
class ElfSection:
    name: str
    sh_type: int
    sh_flags: int
    vaddr: int
    offset: int
    size: int
    entsize: int


class ElfAArch64Binary:
    """Lightweight read-only view of an AArch64 ELF64 shared object."""

    def __init__(self, path: str) -> None:
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()

        if self.data[:4] != b"\x7fELF" or self.data[4] != 2 or self.data[5] != 1:
            raise ValueError(f"{path}: not a little-endian ELF64 binary")

        e_machine = struct.unpack_from("<H", self.data, 18)[0]
        if e_machine != 183:  # EM_AARCH64
            raise ValueError(f"{path}: expected EM_AARCH64 (183), got {e_machine}")

        e_phoff = struct.unpack_from("<Q", self.data, 32)[0]
        e_shoff = struct.unpack_from("<Q", self.data, 40)[0]
        e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
            "<HHHHH", self.data, 54
        )

        self.loads: List[Tuple[int, int, int]] = []
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz, _memsz = struct.unpack_from(
                "<IIQQQQQ", self.data, off
            )
            if p_type == 1:  # PT_LOAD
                self.loads.append((p_vaddr, p_offset, p_filesz))

        sh_end = e_shoff + e_shnum * e_shentsize
        if sh_end > len(self.data):
            raise ValueError(
                f"{path}: truncated/corrupted ELF64 section headers "
                f"(e_shoff+e_shnum*e_shentsize={sh_end} > file_size={len(self.data)}, "
                f"missing {sh_end - len(self.data)} bytes)"
            )
        shstr_off = struct.unpack_from("<Q", self.data, e_shoff + e_shstrndx * e_shentsize + 24)[0]
        self.sections: Dict[str, ElfSection] = {}
        for i in range(e_shnum):
            off = e_shoff + i * e_shentsize
            sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size = struct.unpack_from(
                "<IIQQQQ", self.data, off
            )
            sh_entsize = struct.unpack_from("<Q", self.data, off + 56)[0]
            end = self.data.index(b"\x00", shstr_off + sh_name)
            name = self.data[shstr_off + sh_name : end].decode("ascii", "replace")
            self.sections[name] = ElfSection(
                name=name,
                sh_type=sh_type,
                sh_flags=sh_flags,
                vaddr=sh_addr,
                offset=sh_offset,
                size=sh_size,
                entsize=sh_entsize,
            )

        self.dynsyms: Dict[str, Tuple[int, int]] = self._parse_dynsym()

    def va_to_off(self, va: int) -> Optional[int]:
        for vaddr, foff, fsz in self.loads:
            if vaddr <= va < vaddr + fsz:
                return foff + (va - vaddr)
        return None

    def read_u32(self, va: int) -> Optional[int]:
        off = self.va_to_off(va)
        if off is None or off + 4 > len(self.data):
            return None
        return struct.unpack_from("<I", self.data, off)[0]

    def read_u64(self, va: int) -> Optional[int]:
        off = self.va_to_off(va)
        if off is None or off + 8 > len(self.data):
            return None
        return struct.unpack_from("<Q", self.data, off)[0]

    def read_cstr(self, va: int, max_len: int = 160) -> Optional[str]:
        off = self.va_to_off(va)
        if off is None:
            return None
        end = self.data.find(b"\x00", off, min(len(self.data), off + max_len))
        if end == -1 or end == off:
            return None
        raw = self.data[off:end]
        if not all(32 <= b < 127 for b in raw):
            return None
        return raw.decode("ascii")

    def build_id(self) -> str:
        sec = self.sections.get(".note.gnu.build-id")
        if not sec or sec.size < 16:
            return "unknown"
        namesz, descsz, _ntype = struct.unpack_from("<III", self.data, sec.offset)
        desc_off = sec.offset + 12 + ((namesz + 3) & ~3)
        return self.data[desc_off : desc_off + descsz].hex()

    def is_stripped(self) -> bool:
        if ".symtab" in self.sections and self.sections[".symtab"].size > 0:
            return False
        dbg = self.sections.get(".gnu_debugdata")
        return dbg is None or dbg.size < 1024

    def _parse_dynsym(self) -> Dict[str, Tuple[int, int]]:
        dynsym = self.sections.get(".dynsym")
        dynstr = self.sections.get(".dynstr")
        if not dynsym or not dynstr or dynsym.entsize == 0:
            return {}
        out: Dict[str, Tuple[int, int]] = {}
        count = dynsym.size // dynsym.entsize
        for i in range(count):
            off = dynsym.offset + i * dynsym.entsize
            st_name, st_info, _other, st_shndx, st_value, st_size = struct.unpack_from(
                "<IBBHQQ", self.data, off
            )
            if st_value == 0 or st_shndx == 0:
                continue
            end = self.data.index(b"\x00", dynstr.offset + st_name)
            name = self.data[dynstr.offset + st_name : end].decode("ascii", "replace")
            out[name] = (st_value, st_size)
        return out


def sign_extend(val: int, bits: int) -> int:
    mask = 1 << (bits - 1)
    return (val ^ mask) - mask


def decode_bl(pc: int, word: int) -> Optional[int]:
    """Return target RVA if word is AArch64 BL, else None."""
    if (word & 0xFC000000) == 0x94000000:
        imm26 = sign_extend(word & 0x03FFFFFF, 26)
        return pc + (imm26 << 2)
    return None


def decode_b(pc: int, word: int) -> Optional[int]:
    """Return target RVA if word is unconditional AArch64 B, else None."""
    if (word & 0xFC000000) == 0x14000000:
        imm26 = sign_extend(word & 0x03FFFFFF, 26)
        return pc + (imm26 << 2)
    return None


def decode_adrp(pc: int, word: int) -> Optional[Tuple[int, int]]:
    """Return (rd, page_va) if word is ADRP, else None."""
    if (word & 0x9F000000) == 0x90000000:
        rd = word & 0x1F
        immhi = (word >> 5) & 0x7FFFF
        immlo = (word >> 29) & 0x3
        imm = sign_extend((immhi << 2) | immlo, 21)
        return rd, (pc & ~0xFFF) + (imm << 12)
    return None


def decode_add_imm64(word: int) -> Optional[Tuple[int, int, int]]:
    """Return (rd, rn, imm12_shifted) if word is 64-bit ADD (immediate), else None."""
    if (word & 0xFF800000) == 0x91000000:
        rd = word & 0x1F
        rn = (word >> 5) & 0x1F
        imm12 = (word >> 10) & 0xFFF
        shift = (word >> 22) & 0x1
        return rd, rn, imm12 << (12 if shift else 0)
    return None


def decode_ldp_uoff64(word: int) -> Optional[Tuple[int, int, int, int]]:
    """Return (rt, rt2, rn, byte_offset) for 64-bit signed-offset LDP."""
    if (word & 0xFFC00000) == 0xA9400000:
        rt = word & 0x1F
        rn = (word >> 5) & 0x1F
        rt2 = (word >> 10) & 0x1F
        imm7 = sign_extend((word >> 15) & 0x7F, 7)
        return rt, rt2, rn, imm7 * 8
    return None


def decode_ldr_uoff32(word: int) -> Optional[Tuple[int, int, int]]:
    """Return (rt, rn, byte_offset) for 32-bit unsigned-offset LDR Wt, [Xn, #imm]."""
    if (word & 0xFFC00000) == 0xB9400000:
        rt = word & 0x1F
        rn = (word >> 5) & 0x1F
        imm12 = (word >> 10) & 0xFFF
        return rt, rn, imm12 * 4
    return None


def decode_ldr_uoff64(word: int) -> Optional[Tuple[int, int, int]]:
    """Return (rt, rn, byte_offset) for 64-bit unsigned-offset LDR Xt, [Xn, #imm]."""
    if (word & 0xFFC00000) == 0xF9400000:
        rt = word & 0x1F
        rn = (word >> 5) & 0x1F
        imm12 = (word >> 10) & 0xFFF
        return rt, rn, imm12 * 8
    return None


def decode_str_uoff64(word: int) -> Optional[Tuple[int, int, int]]:
    """Return (rt, rn, byte_offset) for 64-bit unsigned-offset STR Xt, [Xn, #imm]."""
    if (word & 0xFFC00000) == 0xF9000000:
        rt = word & 0x1F
        rn = (word >> 5) & 0x1F
        imm12 = (word >> 10) & 0xFFF
        return rt, rn, imm12 * 8
    return None


def decode_ldrb_uoff(word: int) -> Optional[Tuple[int, int, int]]:
    """Return (rt, rn, byte_offset) for unsigned-offset LDRB Wt, [Xn, #imm]."""
    if (word & 0xFFC00000) == 0x39400000:
        rt = word & 0x1F
        rn = (word >> 5) & 0x1F
        imm12 = (word >> 10) & 0xFFF
        return rt, rn, imm12
    return None


def decode_cbz_cbnz32(pc: int, word: int) -> Optional[Tuple[bool, int, int]]:
    """Return (is_cbnz, rt, target_va) for 32-bit CBZ/CBNZ."""
    op = word & 0xFF000000
    if op in (0x34000000, 0x35000000):
        rt = word & 0x1F
        imm19 = sign_extend((word >> 5) & 0x7FFFF, 19)
        return (op == 0x35000000), rt, pc + (imm19 << 2)
    return None


def decode_tbnz32(pc: int, word: int) -> Optional[Tuple[int, int, int]]:
    """Return (rt, bit, target_va) for 32-bit TBNZ."""
    if (word & 0xFF000000) == 0x37000000:
        rt = word & 0x1F
        bit = (word >> 19) & 0x1F
        imm14 = sign_extend((word >> 5) & 0x3FFF, 14)
        return rt, bit, pc + (imm14 << 2)
    return None
