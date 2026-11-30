#!/usr/bin/env python3
"""Embed a guest AArch64 ELF64 shared library into a compiler binary.

Generates:
  1. A zlib-compressed payload file (`--out-bin`) containing either:
     - `--strip-text` (non-JIT / full-closure builds): the ELF64 image with
       code and unwind sections (`.text`, `.plt`, `.eh_frame`, `.eh_frame_hdr`,
       `.rela.plt`) zeroed out before compression. All ELF headers, program
       headers, section headers, Build-ID (`.note.gnu.build-id`), dynamic
       tables, relocations (`.rela.dyn`, `.relr.dyn`), `.rodata`, `.data.rel.ro`,
       `.got`, `.got.plt`, and `.data` remain byte-for-byte intact so virtual
       addresses and relocation offsets are unchanged while the zeroed `.text`
       collapses to a few kilobytes under zlib.
     - `--keep-text` (JIT builds): the full, unstripped ELF64 image compressed
       with zlib so runtime JIT (`libmali_jit.so`) can disassemble `.text`
       directly from an in-memory `memfd` without requiring external `.so` files.
  2. A small GNU-as `.S` file (`--out-asm`) using `.incbin` that exports:
       - `<prefix>_data` (uint8_t[])
       - `<prefix>_compressed_size` (uint64_t)
       - `<prefix>_uncompressed_size` (uint64_t)
       - `<prefix>_flags` (uint32_t; bit 0 = MALI_EMBEDDED_FLAG_TEXT_STRIPPED)
"""

import argparse
import os
import struct
import sys
import zlib

MALI_EMBEDDED_FLAG_TEXT_STRIPPED = 1

# Sections safe to zero when runtime JIT is disabled (MALI_AOT_NO_JIT=1).
# AOT-lifted x86-64 code never executes guest AArch64 instructions or reads
# guest DWARF unwind tables, while .rodata/.data/.got/.rel* remain intact.
STRIPPABLE_CODE_SECTIONS = frozenset({
    ".text",
    ".plt",
    ".eh_frame",
    ".eh_frame_hdr",
    ".rela.plt",
})


def parse_elf64_sections(data: bytes):
    """Parse ELF64 section headers and return a list of (name, sh_addr, sh_offset, sh_size, sh_type)."""
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ValueError("Input is not a valid little-endian ELF64 binary")

    e_shoff = struct.unpack_from("<Q", data, 0x28)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    if e_shoff == 0 or e_shnum == 0 or e_shstrndx >= e_shnum:
        raise ValueError("ELF64 binary has no valid section header table")

    shstr_hdr = e_shoff + e_shstrndx * e_shentsize
    shstr_off = struct.unpack_from("<Q", data, shstr_hdr + 24)[0]
    shstr_sz = struct.unpack_from("<Q", data, shstr_hdr + 32)[0]
    shstr_end = shstr_off + shstr_sz
    if shstr_end > len(data):
        raise ValueError("Section header string table extends past EOF")

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type = struct.unpack_from("<II", data, off)
        sh_addr, sh_offset, sh_size = struct.unpack_from("<QQQ", data, off + 16)
        name_start = shstr_off + sh_name
        name_end = data.find(b"\x00", name_start, shstr_end)
        if name_end < 0:
            name_end = shstr_end
        name = data[name_start:name_end].decode("utf-8", errors="replace")
        sections.append((name, sh_addr, sh_offset, sh_size, sh_type))
    return sections


def count_text_ldr_literals(data: bytes, text_addr: int, text_off: int, text_sz: int) -> int:
    """Count AArch64 LDR-literal instructions in .text whose target lies inside .text."""
    in_text_targets = 0
    end_off = min(len(data), text_off + text_sz)
    for off in range(text_off, end_off - 3, 4):
        insn = struct.unpack_from("<I", data, off)[0]
        # LDR (literal) family: (insn & 0x3B000000) == 0x18000000, excluding PRFM (0xD8000000).
        if (insn & 0x3B000000) == 0x18000000 and (insn & 0xFF000000) != 0xD8000000:
            imm19 = (insn >> 5) & 0x7FFFF
            if imm19 & 0x40000:
                imm19 -= 0x80000
            pc = text_addr + (off - text_off)
            tgt = pc + (imm19 << 2)
            if text_addr <= tgt < text_addr + text_sz:
                in_text_targets += 1
    return in_text_targets


def strip_code_sections(data: bytes, force_strip_text: bool = False):
    """Return (patched_bytes, stripped_bytes_total, stripped_section_names)."""
    sections = parse_elf64_sections(data)
    buf = bytearray(data)
    stripped_total = 0
    stripped_names = []

    for name, sh_addr, sh_offset, sh_size, sh_type in sections:
        if name not in STRIPPABLE_CODE_SECTIONS:
            continue
        # SHT_NOBITS (8) has no file backing.
        if sh_type == 8 or sh_size == 0:
            continue
        if sh_offset + sh_size > len(buf):
            raise ValueError(f"Section {name} extends past EOF")
        if name == ".text" and not force_strip_text:
            lit_count = count_text_ldr_literals(data, sh_addr, sh_offset, sh_size)
            if lit_count > 0:
                raise RuntimeError(
                    f"Refusing to strip .text: found {lit_count} PC-relative LDR literal "
                    f"instruction(s) targeting .text (pass --force-strip-text to override)"
                )
        buf[sh_offset : sh_offset + sh_size] = b"\x00" * sh_size
        stripped_total += sh_size
        stripped_names.append(f"{name}({sh_size})")

    return bytes(buf), stripped_total, stripped_names


def write_asm_wrapper(asm_path: str, bin_path: str, symbol_prefix: str,
                      compressed_size: int, uncompressed_size: int, flags: int):
    """Emit a GNU-as .S file embedding bin_path via .incbin."""
    abs_bin = os.path.abspath(bin_path).replace("\\", "\\\\").replace('"', '\\"')
    content = (
        "/* Auto-generated by scripts/embed_guest_so.py. Do not edit. */\n"
        ".section .rodata, \"a\", @progbits\n"
        ".balign 16\n"
        f".globl {symbol_prefix}_data\n"
        f".type {symbol_prefix}_data, @object\n"
        f"{symbol_prefix}_data:\n"
        f"    .incbin \"{abs_bin}\"\n"
        f".size {symbol_prefix}_data, . - {symbol_prefix}_data\n"
        "\n"
        ".balign 8\n"
        f".globl {symbol_prefix}_compressed_size\n"
        f".type {symbol_prefix}_compressed_size, @object\n"
        f"{symbol_prefix}_compressed_size:\n"
        f"    .quad {compressed_size}\n"
        f".size {symbol_prefix}_compressed_size, 8\n"
        "\n"
        ".balign 8\n"
        f".globl {symbol_prefix}_uncompressed_size\n"
        f".type {symbol_prefix}_uncompressed_size, @object\n"
        f"{symbol_prefix}_uncompressed_size:\n"
        f"    .quad {uncompressed_size}\n"
        f".size {symbol_prefix}_uncompressed_size, 8\n"
        "\n"
        ".balign 4\n"
        f".globl {symbol_prefix}_flags\n"
        f".type {symbol_prefix}_flags, @object\n"
        f"{symbol_prefix}_flags:\n"
        f"    .long {flags}\n"
        f".size {symbol_prefix}_flags, 4\n"
        "\n"
        ".section .note.GNU-stack, \"\", @progbits\n"
    )
    with open(asm_path, "w", encoding="utf-8") as f:
        f.write(content)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Embed a guest AArch64 ELF64 .so into an executable.")
    ap.add_argument("--input", required=True, help="Path to guest ELF64 .so file")
    ap.add_argument("--symbol-prefix", required=True,
                    help="C symbol prefix (e.g. mali_embedded_driver_so or mali_embedded_libcpp_so)")
    ap.add_argument("--out-bin", required=True, help="Output zlib-compressed payload path")
    ap.add_argument("--out-asm", required=True, help="Output GNU-as .S wrapper path")
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--strip-text", action="store_true",
                      help="Zero .text/.plt/.eh_frame* before compressing (for non-JIT builds)")
    mode.add_argument("--keep-text", action="store_true",
                      help="Preserve full ELF including .text (for JIT builds)")
    ap.add_argument("--force-strip-text", action="store_true",
                    help="Strip .text even if PC-relative LDR literal pools are detected")
    ap.add_argument("--level", type=int, default=6, help="zlib compression level (1-9, default 6)")
    args = ap.parse_args(argv)

    with open(args.input, "rb") as f:
        raw = f.read()

    flags = 0
    if args.strip_text:
        payload_uncompressed, stripped_bytes, stripped_names = strip_code_sections(
            raw, force_strip_text=args.force_strip_text
        )
        flags |= MALI_EMBEDDED_FLAG_TEXT_STRIPPED
    else:
        # Still validate ELF64 structure up front so build fails early on bad input.
        parse_elf64_sections(raw)
        payload_uncompressed = raw
        stripped_bytes = 0
        stripped_names = []

    compressed = zlib.compress(payload_uncompressed, level=args.level)

    os.makedirs(os.path.dirname(os.path.abspath(args.out_bin)), exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(args.out_asm)), exist_ok=True)

    with open(args.out_bin, "wb") as f:
        f.write(compressed)

    write_asm_wrapper(
        asm_path=args.out_asm,
        bin_path=args.out_bin,
        symbol_prefix=args.symbol_prefix,
        compressed_size=len(compressed),
        uncompressed_size=len(payload_uncompressed),
        flags=flags,
    )

    mode_str = "strip-text" if args.strip_text else "keep-text"
    print(
        f"[embed_guest_so] {os.path.basename(args.input)} ({mode_str}): "
        f"raw={len(raw)}B, zeroed={stripped_bytes}B, zlib={len(compressed)}B "
        f"({100.0 * len(compressed) / max(1, len(raw)):.1f}%)"
        + (f" [{', '.join(stripped_names)}]" if stripped_names else "")
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
