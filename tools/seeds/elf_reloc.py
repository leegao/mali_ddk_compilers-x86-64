"""Pure-Python ELF64 AArch64 binary parser for AOT closure bootstrapping.

Parses PT_LOAD segments, section headers, .dynsym/.dynstr, .rela.dyn
(R_AARCH64_RELATIVE and R_AARCH64_ABS64), .eh_frame FDE function starts,
.init_array entries, and GNU build-id with zero external dependencies.
"""

from __future__ import annotations

import bisect
import struct
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple

R_AARCH64_ABS64 = 257
R_AARCH64_RELATIVE = 1027
PT_LOAD = 1
PT_NOTE = 4
SHT_SYMTAB = 2
SHT_RELA = 4
SHT_DYNSYM = 11
SHT_INIT_ARRAY = 14
SHF_EXECINSTR = 0x4


@dataclass
class Segment:
    vaddr: int
    offset: int
    filesz: int
    memsz: int
    flags: int


@dataclass
class Section:
    name: str
    sh_type: int
    flags: int
    addr: int
    offset: int
    size: int
    link: int
    entsize: int


@dataclass
class ElfBinary:
    path: str
    data: bytes
    segments: List[Segment] = field(default_factory=list)
    sections: Dict[str, Section] = field(default_factory=dict)
    dynsyms: Dict[str, int] = field(default_factory=dict)
    dynsym_by_idx: List[Tuple[str, int]] = field(default_factory=list)
    symtab_by_addr: Dict[int, str] = field(default_factory=dict)
    rel_relative: Dict[int, int] = field(default_factory=dict)  # r_offset -> r_addend
    rel_abs64: Dict[int, Tuple[str, int]] = field(default_factory=dict)  # r_offset -> (sym, addend)
    func_ranges: List[Tuple[int, int]] = field(default_factory=list)  # sorted (start, size)
    func_starts: Set[int] = field(default_factory=set)
    _func_start_list: List[int] = field(default_factory=list)
    init_array: List[int] = field(default_factory=list)
    build_id: str = ""
    text_range: Tuple[int, int] = (0, 0)

    def vaddr_to_off(self, va: int) -> Optional[int]:
        for seg in self.segments:
            if seg.vaddr <= va < seg.vaddr + seg.filesz:
                return seg.offset + (va - seg.vaddr)
        return None

    def read_u64(self, va: int) -> Optional[int]:
        off = self.vaddr_to_off(va)
        if off is None or off + 8 > len(self.data):
            return None
        return struct.unpack_from("<Q", self.data, off)[0]

    def read_i64(self, va: int) -> Optional[int]:
        off = self.vaddr_to_off(va)
        if off is None or off + 8 > len(self.data):
            return None
        return struct.unpack_from("<q", self.data, off)[0]

    def read_bytes(self, va: int, size: int) -> Optional[bytes]:
        off = self.vaddr_to_off(va)
        if off is None or off + size > len(self.data):
            return None
        return self.data[off : off + size]

    def is_exec_addr(self, va: int) -> bool:
        lo, hi = self.text_range
        return lo <= va < hi and (va & 3) == 0

    def func_size(self, start_va: int) -> int:
        idx = bisect.bisect_left(self._func_start_list, start_va)
        if idx < len(self.func_ranges) and self.func_ranges[idx][0] == start_va:
            return self.func_ranges[idx][1]
        return 0

    def containing_func(self, va: int) -> Optional[int]:
        idx = bisect.bisect_right(self._func_start_list, va) - 1
        if idx >= 0:
            st, sz = self.func_ranges[idx]
            if st <= va < st + sz:
                return st
        return None


def _read_cstr(blob: bytes, off: int) -> str:
    end = blob.find(b"\x00", off)
    if end < 0:
        return ""
    return blob[off:end].decode("utf-8", errors="replace")


def _read_uleb128(buf: bytes, pos: int) -> Tuple[int, int]:
    res = 0
    shift = 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        res |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            break
        shift += 7
    return res, pos


def _read_sleb128(buf: bytes, pos: int) -> Tuple[int, int]:
    res = 0
    shift = 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        res |= (b & 0x7F) << shift
        shift += 7
        if (b & 0x80) == 0:
            if shift < 64 and (b & 0x40):
                res |= -(1 << shift)
            break
    return res, pos


def _decode_eh_ptr(buf: bytes, pos: int, enc: int, pc_va: int) -> Tuple[int, int]:
    fmt = enc & 0x0F
    app = enc & 0x70
    if enc == 0xFF:
        return 0, pos
    if fmt == 0x00 or fmt == 0x04:  # absptr / udata8
        val = struct.unpack_from("<Q", buf, pos)[0]
        pos += 8
    elif fmt == 0x01:  # uleb128
        val, pos = _read_uleb128(buf, pos)
    elif fmt == 0x02:  # udata2
        val = struct.unpack_from("<H", buf, pos)[0]
        pos += 2
    elif fmt == 0x03:  # udata4
        val = struct.unpack_from("<I", buf, pos)[0]
        pos += 4
    elif fmt == 0x09:  # sleb128
        val, pos = _read_sleb128(buf, pos)
    elif fmt == 0x0A:  # sdata2
        val = struct.unpack_from("<h", buf, pos)[0]
        pos += 2
    elif fmt == 0x0B:  # sdata4
        val = struct.unpack_from("<i", buf, pos)[0]
        pos += 4
    elif fmt == 0x0C:  # sdata8
        val = struct.unpack_from("<q", buf, pos)[0]
        pos += 8
    else:
        return 0, pos
    if app == 0x10:  # DW_EH_PE_pcrel
        val = (pc_va + val) & 0xFFFFFFFFFFFFFFFF
    return val, pos


def _parse_eh_frame(blob: bytes, sec: Section) -> List[Tuple[int, int]]:
    """Extract (pc_begin, pc_range) for all FDEs in .eh_frame."""
    buf = blob[sec.offset : sec.offset + sec.size]
    base_va = sec.addr
    pos = 0
    end = len(buf)
    cie_ptr_enc: Dict[int, int] = {}
    ranges: List[Tuple[int, int]] = []

    while pos + 4 <= end:
        entry_start = pos
        length = struct.unpack_from("<I", buf, pos)[0]
        pos += 4
        if length == 0:
            break
        if length == 0xFFFFFFFF:
            if pos + 8 > end:
                break
            length = struct.unpack_from("<Q", buf, pos)[0]
            pos += 8
        next_pos = pos + length
        if next_pos > end or pos + 4 > next_pos:
            break
        cie_id = struct.unpack_from("<I", buf, pos)[0]
        id_pos = pos
        pos += 4
        if cie_id == 0:
            # CIE
            if pos >= next_pos:
                pos = next_pos
                continue
            version = buf[pos]
            pos += 1
            aug_end = buf.find(b"\x00", pos, next_pos)
            if aug_end < 0:
                pos = next_pos
                continue
            aug = buf[pos:aug_end].decode("ascii", errors="ignore")
            pos = aug_end + 1
            if version >= 4:
                pos += 2
            _, pos = _read_uleb128(buf, pos)  # code_align
            _, pos = _read_sleb128(buf, pos)  # data_align
            if version == 1:
                pos += 1
            else:
                _, pos = _read_uleb128(buf, pos)
            fde_enc = 0x00
            if aug.startswith("z"):
                _, pos = _read_uleb128(buf, pos)  # aug_len
                for ch in aug[1:]:
                    if ch == "R" and pos < next_pos:
                        fde_enc = buf[pos]
                        pos += 1
                    elif ch == "L" and pos < next_pos:
                        pos += 1
                    elif ch == "P" and pos < next_pos:
                        p_enc = buf[pos]
                        pos += 1
                        _, pos = _decode_eh_ptr(buf, pos, p_enc, base_va + pos)
            cie_ptr_enc[entry_start] = fde_enc
        else:
            cie_off = id_pos - cie_id
            enc = cie_ptr_enc.get(cie_off, 0x1B)  # default sdata4|pcrel
            pc_begin, pos = _decode_eh_ptr(buf, pos, enc, base_va + pos)
            pc_range, pos = _decode_eh_ptr(buf, pos, enc & 0x0F, 0)
            if pc_begin > 0 and 4 <= pc_range <= 0x200000:
                ranges.append((pc_begin, pc_range))
        pos = next_pos
    ranges.sort()
    return ranges


def load_elf(path: str) -> ElfBinary:
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"\x7fELF" or data[4] != 2:
        raise ValueError(f"Not an ELF64 binary: {path}")

    elf = ElfBinary(path=path, data=data)
    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 54)

    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from("<IIQQQQQQ", data, off)
        if p_type == PT_LOAD:
            elf.segments.append(Segment(p_vaddr, p_offset, p_filesz, p_memsz, p_flags))
        elif p_type == PT_NOTE and p_filesz >= 16:
            # Parse GNU build-id note (type == 3, name == "GNU\0")
            npos = p_offset
            nend = p_offset + p_filesz
            while npos + 12 <= nend:
                namesz, descsz, ntype = struct.unpack_from("<III", data, npos)
                npos += 12
                name = data[npos : npos + namesz]
                npos += (namesz + 3) & ~3
                desc = data[npos : npos + descsz]
                npos += (descsz + 3) & ~3
                if ntype == 3 and name.startswith(b"GNU"):
                    elf.build_id = desc.hex()

    # Section headers
    shstr_hdr_off = e_shoff + e_shstrndx * e_shentsize
    shstr_off = struct.unpack_from("<Q", data, shstr_hdr_off + 24)[0]
    raw_secs: List[Section] = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, _, _, sh_entsize = struct.unpack_from(
            "<IIQQQQIIQQ", data, off
        )
        name = _read_cstr(data, shstr_off + sh_name)
        sec = Section(name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_entsize)
        raw_secs.append(sec)
        elf.sections[name] = sec

    if ".text" in elf.sections:
        t = elf.sections[".text"]
        elf.text_range = (t.addr, t.addr + t.size)

    # .dynsym + .dynstr
    if ".dynsym" in elf.sections:
        ds = elf.sections[".dynsym"]
        dstr = raw_secs[ds.link]
        es = ds.entsize or 24
        for off in range(ds.offset, ds.offset + ds.size, es):
            st_name, _, _, _, st_value, _ = struct.unpack_from("<IBBHQQ", data, off)
            sname = _read_cstr(data, dstr.offset + st_name)
            elf.dynsym_by_idx.append((sname, st_value))
            if sname and st_value:
                elf.dynsyms[sname] = st_value

    # Optional .symtab (present on Google r54p3, absent on stripped MediaTek DDKs)
    if ".symtab" in elf.sections:
        st = elf.sections[".symtab"]
        sstr = raw_secs[st.link]
        es = st.entsize or 24
        for off in range(st.offset, st.offset + st.size, es):
            st_name, st_info, _, _, st_value, _ = struct.unpack_from("<IBBHQQ", data, off)
            if st_value and (st_info & 0xF) == 2:  # STT_FUNC
                sname = _read_cstr(data, sstr.offset + st_name)
                if sname:
                    elf.symtab_by_addr[st_value] = sname

    # .relr.dyn (SHT_RELR=19 / SHT_ANDROID_RELR=0x6fffff00): packed relative relocations
    if ".relr.dyn" in elf.sections:
        rr = elf.sections[".relr.dyn"]
        n_words = rr.size // 8
        words = struct.unpack_from(f"<{n_words}Q", data, rr.offset)
        where = 0
        for entry in words:
            if (entry & 1) == 0:
                where = entry
                val = elf.read_u64(where)
                if val is not None:
                    elf.rel_relative[where] = val
                where += 8
            else:
                bitmap = entry >> 1
                bit = 0
                while bitmap:
                    if bitmap & 1:
                        slot = where + bit * 8
                        val = elf.read_u64(slot)
                        if val is not None:
                            elf.rel_relative[slot] = val
                    bitmap >>= 1
                    bit += 1
                where += 63 * 8

    # .rela.dyn (standard SHT_RELA == 4 only; Android APS2 SHT_ANDROID_RELA is packed)
    if ".rela.dyn" in elf.sections and elf.sections[".rela.dyn"].sh_type == SHT_RELA:
        rd = elf.sections[".rela.dyn"]
        es = rd.entsize or 24
        for off in range(rd.offset, rd.offset + rd.size, es):
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", data, off)
            r_type = r_info & 0xFFFFFFFF
            r_sym = r_info >> 32
            if r_type == R_AARCH64_RELATIVE:
                elf.rel_relative[r_offset] = r_addend & 0xFFFFFFFFFFFFFFFF
            elif r_type == R_AARCH64_ABS64:
                sname = elf.dynsym_by_idx[r_sym][0] if r_sym < len(elf.dynsym_by_idx) else ""
                elf.rel_abs64[r_offset] = (sname, r_addend)

    # .eh_frame FDEs
    if ".eh_frame" in elf.sections:
        elf.func_ranges = _parse_eh_frame(data, elf.sections[".eh_frame"])
        # Deduplicate by start address keeping max size
        dedup: Dict[int, int] = {}
        for st, sz in elf.func_ranges:
            if st not in dedup or sz > dedup[st]:
                dedup[st] = sz
        elf.func_ranges = sorted(dedup.items())
        elf._func_start_list = [st for st, _ in elf.func_ranges]
        elf.func_starts = set(elf._func_start_list)

    # .init_array
    if ".init_array" in elf.sections:
        ia = elf.sections[".init_array"]
        for va in range(ia.addr, ia.addr + ia.size, 8):
            tgt = elf.rel_relative.get(va)
            if tgt is None:
                tgt = elf.read_u64(va) or 0
            if elf.is_exec_addr(tgt):
                elf.init_array.append(tgt)

    return elf
