"""Shared, bounds-checked pure-Python ELF64 parser for tools/ and scripts/."""
from __future__ import annotations

from dataclasses import dataclass
import struct
from typing import List, Optional, Tuple

ELF_MAGIC = b"\x7fELF"
ELFCLASS32 = 1
ELFCLASS64 = 2
EM_AARCH64 = 183
PT_LOAD = 1
PT_DYNAMIC = 2
PT_NOTE = 4


@dataclass(frozen=True)
class Elf64Header:
    e_class: int
    e_type: int
    e_machine: int
    e_entry: int
    e_phoff: int
    e_shoff: int
    e_phentsize: int
    e_phnum: int
    e_shentsize: int
    e_shnum: int
    e_shstrndx: int


@dataclass(frozen=True)
class Elf64Phdr:
    p_type: int
    p_flags: int
    p_offset: int
    p_vaddr: int
    p_paddr: int
    p_filesz: int
    p_memsz: int
    p_align: int


@dataclass(frozen=True)
class Elf64Shdr:
    index: int
    name: str
    sh_name: int
    sh_type: int
    sh_flags: int
    sh_addr: int
    sh_offset: int
    sh_size: int
    sh_link: int
    sh_info: int
    sh_addralign: int
    sh_entsize: int


def read_cstr(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        return ""
    end = buf.find(b"\x00", off)
    if end < 0:
        end = len(buf)
    return buf[off:end].decode("utf-8", errors="replace")


def parse_elf64_header(data: bytes) -> Elf64Header:
    if len(data) < 64 or data[:4] != ELF_MAGIC:
        raise ValueError("Not a valid ELF binary")
    e_class = data[4]
    if e_class != ELFCLASS64:
        raise ValueError(f"Expected ELF64 (class=2), got class={e_class}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_entry, e_phoff, e_shoff = struct.unpack_from("<QQQ", data, 24)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 54)
    return Elf64Header(
        e_class=e_class,
        e_type=e_type,
        e_machine=e_machine,
        e_entry=e_entry,
        e_phoff=e_phoff,
        e_shoff=e_shoff,
        e_phentsize=e_phentsize,
        e_phnum=e_phnum,
        e_shentsize=e_shentsize,
        e_shnum=e_shnum,
        e_shstrndx=e_shstrndx,
    )


def parse_elf64_phdrs(data: bytes, hdr: Optional[Elf64Header] = None) -> List[Elf64Phdr]:
    if hdr is None:
        hdr = parse_elf64_header(data)
    phdrs: List[Elf64Phdr] = []
    if hdr.e_phoff == 0 or hdr.e_phnum == 0 or hdr.e_phentsize < 56:
        return phdrs
    for i in range(hdr.e_phnum):
        off = hdr.e_phoff + i * hdr.e_phentsize
        if off + 56 > len(data):
            break
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", data, off
        )
        phdrs.append(
            Elf64Phdr(
                p_type=p_type,
                p_flags=p_flags,
                p_offset=p_offset,
                p_vaddr=p_vaddr,
                p_paddr=p_paddr,
                p_filesz=p_filesz,
                p_memsz=p_memsz,
                p_align=p_align,
            )
        )
    return phdrs


def parse_elf64_shdrs(data: bytes, hdr: Optional[Elf64Header] = None) -> List[Elf64Shdr]:
    if hdr is None:
        hdr = parse_elf64_header(data)
    if hdr.e_shoff == 0 or hdr.e_shnum == 0 or hdr.e_shentsize < 64:
        return []
    shstr_bytes = b""
    if hdr.e_shstrndx < hdr.e_shnum:
        shstr_hdr = hdr.e_shoff + hdr.e_shstrndx * hdr.e_shentsize
        if shstr_hdr + 40 <= len(data):
            shstr_off, shstr_sz = struct.unpack_from("<QQ", data, shstr_hdr + 24)
            if shstr_off + shstr_sz <= len(data):
                shstr_bytes = data[shstr_off : shstr_off + shstr_sz]
    shdrs: List[Elf64Shdr] = []
    for i in range(hdr.e_shnum):
        off = hdr.e_shoff + i * hdr.e_shentsize
        if off + 64 > len(data):
            break
        (
            sh_name,
            sh_type,
            sh_flags,
            sh_addr,
            sh_offset,
            sh_size,
            sh_link,
            sh_info,
            sh_addralign,
            sh_entsize,
        ) = struct.unpack_from("<IIQQQQIIQQ", data, off)
        name = read_cstr(shstr_bytes, sh_name) if shstr_bytes else ""
        shdrs.append(
            Elf64Shdr(
                index=i,
                name=name,
                sh_name=sh_name,
                sh_type=sh_type,
                sh_flags=sh_flags,
                sh_addr=sh_addr,
                sh_offset=sh_offset,
                sh_size=sh_size,
                sh_link=sh_link,
                sh_info=sh_info,
                sh_addralign=sh_addralign,
                sh_entsize=sh_entsize,
            )
        )
    return shdrs


def find_elf64_section(data: bytes, name: str, hdr: Optional[Elf64Header] = None) -> Optional[Elf64Shdr]:
    for sh in parse_elf64_shdrs(data, hdr):
        if sh.name == name:
            return sh
    return None


def parse_elf32_shdrs(data: bytes) -> dict[str, tuple[int, int, int]]:
    """Parse ELF32 section headers into {name: (sh_addr, sh_offset, sh_size)}."""
    if len(data) < 52 or data[:4] != ELF_MAGIC or data[4] != ELFCLASS32:
        raise ValueError("Not a valid ELF32 binary")
    e_shoff, _, _, _, _, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<IIHHHHHH", data, 32)
    secs: dict[str, tuple[int, int, int]] = {}
    if e_shoff == 0 or e_shnum == 0 or e_shoff + e_shnum * e_shentsize > len(data):
        return secs
    shstr_off = struct.unpack_from("<I", data, e_shoff + e_shstrndx * e_shentsize + 16)[0]
    for i in range(e_shnum):
        sh_name, _, _, sh_addr, sh_offset, sh_size = struct.unpack_from(
            "<IIIIII", data, e_shoff + i * e_shentsize
        )
        name = read_cstr(data, shstr_off + sh_name)
        secs[name] = (sh_addr, sh_offset, sh_size)
    return secs
