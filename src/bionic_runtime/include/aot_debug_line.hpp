#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/**
 * Async-signal-safe, malloc-free in-process DWARF v2-v5 `.debug_line` resolver
 * shared by both `ddk_compiler` and `ddk_vulkan_icd` crash diagnostics.
 *
 * Resolves a runtime host PC back to either a lifted DWARF source location
 * (`file:line`) or a synthetic guest RVA emitted by `bionic2llvm`
 * (`file="libGLES_mali.so"`, `line=<guest_rva>`).
 */
namespace aot_debug_line {

struct LineResult {
    bool found = false;
    char file[256] = {};
    uint32_t line = 0;
    uint32_t column = 0;
    bool is_guest_rva = false;
    uint64_t guest_rva = 0;
};

namespace detail {

constexpr size_t kMaxFiles = 1024;
constexpr size_t kMaxFormats = 16;
constexpr size_t kMaxStdOpcodes = 64;

struct DwarfDebugSections {
    const uint8_t *debug_line = nullptr;
    size_t debug_line_len = 0;
    const uint8_t *debug_str = nullptr;
    size_t debug_str_len = 0;
    const uint8_t *debug_line_str = nullptr;
    size_t debug_line_str_len = 0;
};

struct DwarfLineHeader {
    bool is64 = false;
    uint16_t version = 0;
    uint8_t addr_size = 8;
    uint8_t min_inst_len = 1;
    uint8_t max_ops_per_inst = 1;
    int8_t line_base = 0;
    uint8_t line_range = 1;
    uint8_t opcode_base = 1;
    uint8_t std_op_lens[kMaxStdOpcodes] = {};
    const uint8_t *prog_start = nullptr;
    const uint8_t *unit_end = nullptr;
};

struct DwarfFileTable {
    const char *files[kMaxFiles] = {};
    size_t count = 0;

    void add(const char *path) {
        if (count < kMaxFiles) {
            files[count++] = path ? path : "";
        }
    }

    const char *get(uint32_t idx) const {
        return (idx < count && files[idx]) ? files[idx] : "";
    }
};

inline uint64_t read_uleb128(const uint8_t *&p, const uint8_t *end) {
    uint64_t res = 0;
    unsigned shift = 0;
    while (p < end) {
        uint8_t b = *p++;
        res |= static_cast<uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) break;
        shift += 7;
        if (shift >= 64) break;
    }
    return res;
}

inline int64_t read_sleb128(const uint8_t *&p, const uint8_t *end) {
    int64_t res = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (p < end) {
        b = *p++;
        res |= static_cast<int64_t>(b & 0x7FU) << shift;
        shift += 7;
        if ((b & 0x80U) == 0) break;
        if (shift >= 64) break;
    }
    if (shift < 64 && (b & 0x40U)) {
        res |= -(1LL << shift);
    }
    return res;
}

inline uint16_t read_u16(const uint8_t *&p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    p += 2;
    return v;
}

inline uint32_t read_u32(const uint8_t *&p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    p += 4;
    return v;
}

inline uint64_t read_u64(const uint8_t *&p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    p += 8;
    return v;
}

inline bool is_synthetic_so_name(const char *f) {
    if (!f || !f[0]) return false;
    if (std::strcmp(f, "libGLES_mali.so") == 0 ||
        std::strcmp(f, "libc++_shared.so") == 0) {
        return true;
    }
    size_t len = std::strlen(f);
    return len > 3 && std::strcmp(f + len - 3, ".so") == 0;
}

inline const char *safe_cstr_at(const uint8_t *sec, size_t sec_len, uint64_t off) {
    if (!sec || off >= sec_len) return "";
    return reinterpret_cast<const char *>(sec + off);
}

inline bool parse_line_header(const uint8_t *&p, const uint8_t *sec_end, DwarfLineHeader &hdr) {
    if (p + 4 > sec_end) return false;
    uint64_t unit_len = read_u32(p);
    hdr.is64 = false;
    if (unit_len == 0xFFFFFFFFU) {
        if (p + 8 > sec_end) return false;
        unit_len = read_u64(p);
        hdr.is64 = true;
    }
    if (unit_len == 0 || p + unit_len > sec_end) return false;
    hdr.unit_end = p + unit_len;

    if (p + 2 > hdr.unit_end) return false;
    hdr.version = read_u16(p);
    if (hdr.version < 2 || hdr.version > 5) return false;

    hdr.addr_size = 8;
    if (hdr.version >= 5) {
        if (p + 2 > hdr.unit_end) return false;
        hdr.addr_size = *p++;
        (void)*p++; // segment_selector_size
    }

    uint64_t header_len = 0;
    if (hdr.is64) {
        if (p + 8 > hdr.unit_end) return false;
        header_len = read_u64(p);
    } else {
        if (p + 4 > hdr.unit_end) return false;
        header_len = read_u32(p);
    }
    if (p + header_len > hdr.unit_end) return false;
    hdr.prog_start = p + header_len;

    if (p + 5 > hdr.prog_start) return false;
    hdr.min_inst_len = *p++;
    hdr.max_ops_per_inst = (hdr.version >= 4) ? *p++ : 1;
    if (hdr.max_ops_per_inst == 0) hdr.max_ops_per_inst = 1;
    (void)*p++; // default_is_stmt
    hdr.line_base = static_cast<int8_t>(*p++);
    hdr.line_range = *p++;
    hdr.opcode_base = *p++;

    size_t std_cnt = (hdr.opcode_base > 0) ? static_cast<size_t>(hdr.opcode_base - 1) : 0;
    if (p + std_cnt > hdr.prog_start) return false;
    for (uint8_t i = 1; i < hdr.opcode_base; ++i) {
        uint8_t v = *p++;
        if (i < kMaxStdOpcodes) hdr.std_op_lens[i] = v;
    }
    return true;
}

inline void parse_v4_file_table(const uint8_t *&p, const uint8_t *prog_start, DwarfFileTable &ft) {
    // Skip include directories list (NUL-terminated strings ending with empty string).
    while (p < prog_start && *p != 0) {
        while (p < prog_start && *p != 0) p++;
        if (p < prog_start) p++;
    }
    if (p < prog_start) p++;

    // DWARF v2-v4 file indices are 1-based.
    ft.add("");
    while (p < prog_start && *p != 0) {
        const char *fn = reinterpret_cast<const char *>(p);
        while (p < prog_start && *p != 0) p++;
        ft.add(fn);
        if (p < prog_start) p++;
        read_uleb128(p, prog_start); // dir_idx
        read_uleb128(p, prog_start); // mtime
        read_uleb128(p, prog_start); // size
    }
}

inline void parse_v5_entry_table(const uint8_t *&p,
                                 const uint8_t *prog_start,
                                 bool is64,
                                 const DwarfDebugSections &secs,
                                 bool capture_paths,
                                 DwarfFileTable &ft) {
    if (p >= prog_start) return;
    uint8_t fmt_cnt = *p++;
    uint64_t ct_arr[kMaxFormats] = {};
    uint64_t fm_arr[kMaxFormats] = {};
    size_t saved_fmts = 0;
    for (uint8_t i = 0; i < fmt_cnt; ++i) {
        uint64_t ct = read_uleb128(p, prog_start);
        uint64_t fm = read_uleb128(p, prog_start);
        if (saved_fmts < kMaxFormats) {
            ct_arr[saved_fmts] = ct;
            fm_arr[saved_fmts] = fm;
            saved_fmts++;
        }
    }

    uint64_t entry_cnt = read_uleb128(p, prog_start);
    for (uint64_t e = 0; e < entry_cnt && p < prog_start; ++e) {
        const char *path = "";
        for (size_t fi = 0; fi < saved_fmts && p <= prog_start; ++fi) {
            uint64_t ct = ct_arr[fi];
            uint64_t fm = fm_arr[fi];
            switch (fm) {
                case 0x08: { // DW_FORM_string
                    const char *s = reinterpret_cast<const char *>(p);
                    while (p < prog_start && *p != 0) p++;
                    if (ct == 1 /* DW_LNCT_path */) path = s;
                    if (p < prog_start) p++;
                    break;
                }
                case 0x0b: p += (p + 1 <= prog_start) ? 1 : 0; break;  // DW_FORM_data1
                case 0x05: p += (p + 2 <= prog_start) ? 2 : 0; break;  // DW_FORM_data2
                case 0x06: p += (p + 4 <= prog_start) ? 4 : 0; break;  // DW_FORM_data4
                case 0x07: p += (p + 8 <= prog_start) ? 8 : 0; break;  // DW_FORM_data8
                case 0x1e: p += (p + 16 <= prog_start) ? 16 : 0; break; // DW_FORM_data16
                case 0x0f: read_uleb128(p, prog_start); break;         // DW_FORM_udata
                case 0x0e: // DW_FORM_strp
                case 0x1f: { // DW_FORM_line_strp
                    uint64_t off = 0;
                    if (is64) {
                        if (p + 8 > prog_start) { p = prog_start; break; }
                        off = read_u64(p);
                    } else {
                        if (p + 4 > prog_start) { p = prog_start; break; }
                        off = read_u32(p);
                    }
                    if (ct == 1 /* DW_LNCT_path */) {
                        path = (fm == 0x1f)
                            ? safe_cstr_at(secs.debug_line_str, secs.debug_line_str_len, off)
                            : safe_cstr_at(secs.debug_str, secs.debug_str_len, off);
                    }
                    break;
                }
                default:
                    p = prog_start;
                    break;
            }
        }
        if (capture_paths) ft.add(path);
    }
}

inline bool execute_line_program(const DwarfLineHeader &hdr,
                                 DwarfFileTable &ft,
                                 uint64_t target_addr,
                                 LineResult &out) {
    const uint8_t *p = hdr.prog_start;
    uint64_t address = 0;
    uint32_t op_index = 0;
    uint32_t file_idx = 1;
    uint32_t line = 1;
    uint32_t column = 0;

    bool has_prev = false;
    uint64_t prev_addr = 0;
    uint32_t prev_file = 1;
    uint32_t prev_line = 1;
    uint32_t prev_col = 0;

    auto advance_pc = [&](uint64_t op_adv) {
        address += hdr.min_inst_len * ((op_index + op_adv) / hdr.max_ops_per_inst);
        op_index = static_cast<uint32_t>((op_index + op_adv) % hdr.max_ops_per_inst);
    };

    auto emit_row = [&](bool is_end_seq) -> bool {
        if (has_prev && target_addr >= prev_addr && target_addr < address) {
            out.found = true;
            out.line = prev_line;
            out.column = prev_col;
            std::snprintf(out.file, sizeof(out.file), "%s", ft.get(prev_file));
            if (is_synthetic_so_name(out.file) && prev_line > 0) {
                out.is_guest_rva = true;
                out.guest_rva = prev_line;
            }
            return true;
        }
        if (is_end_seq) {
            has_prev = false;
        } else {
            has_prev = true;
            prev_addr = address;
            prev_file = file_idx;
            prev_line = line;
            prev_col = column;
        }
        return false;
    };

    while (p < hdr.unit_end) {
        uint8_t op = *p++;
        if (op == 0) {
            uint64_t ext_len = read_uleb128(p, hdr.unit_end);
            if (p + ext_len > hdr.unit_end) break;
            const uint8_t *ext_end = p + ext_len;
            if (p < ext_end) {
                uint8_t sub = *p++;
                if (sub == 1 /* DW_LNE_end_sequence */) {
                    if (emit_row(true)) return true;
                    address = 0;
                    op_index = 0;
                    file_idx = 1;
                    line = 1;
                    column = 0;
                } else if (sub == 2 /* DW_LNE_set_address */) {
                    if (hdr.addr_size == 8 && p + 8 <= ext_end) address = read_u64(p);
                    else if (hdr.addr_size == 4 && p + 4 <= ext_end) address = read_u32(p);
                    op_index = 0;
                } else if (sub == 3 /* DW_LNE_define_file */) {
                    const char *fn = reinterpret_cast<const char *>(p);
                    while (p < ext_end && *p != 0) p++;
                    ft.add(fn);
                    if (p < ext_end) p++;
                    read_uleb128(p, ext_end);
                    read_uleb128(p, ext_end);
                    read_uleb128(p, ext_end);
                }
            }
            p = ext_end;
        } else if (op < hdr.opcode_base) {
            switch (op) {
                case 1: /* DW_LNS_copy */
                    if (emit_row(false)) return true;
                    break;
                case 2: /* DW_LNS_advance_pc */
                    advance_pc(read_uleb128(p, hdr.unit_end));
                    break;
                case 3: /* DW_LNS_advance_line */
                    line = static_cast<uint32_t>(static_cast<int64_t>(line) + read_sleb128(p, hdr.unit_end));
                    break;
                case 4: /* DW_LNS_set_file */
                    file_idx = static_cast<uint32_t>(read_uleb128(p, hdr.unit_end));
                    break;
                case 5: /* DW_LNS_set_column */
                    column = static_cast<uint32_t>(read_uleb128(p, hdr.unit_end));
                    break;
                case 6: /* DW_LNS_negate_stmt */
                case 7: /* DW_LNS_set_basic_block */
                    break;
                case 8: /* DW_LNS_const_add_pc */
                    advance_pc(hdr.line_range ? ((255U - hdr.opcode_base) / hdr.line_range) : 0);
                    break;
                case 9: /* DW_LNS_fixed_advance_pc */
                    if (p + 2 <= hdr.unit_end) address += read_u16(p);
                    op_index = 0;
                    break;
                case 10: /* DW_LNS_set_prologue_end */
                case 11: /* DW_LNS_set_epilogue_begin */
                    break;
                case 12: /* DW_LNS_set_isa */
                    read_uleb128(p, hdr.unit_end);
                    break;
                default: {
                    uint8_t n = (op < kMaxStdOpcodes) ? hdr.std_op_lens[op] : 0;
                    for (uint8_t a = 0; a < n; ++a) read_uleb128(p, hdr.unit_end);
                    break;
                }
            }
        } else {
            uint8_t adj = static_cast<uint8_t>(op - hdr.opcode_base);
            advance_pc(hdr.line_range ? (adj / hdr.line_range) : 0);
            int64_t l_inc = static_cast<int64_t>(hdr.line_base) +
                            static_cast<int64_t>(hdr.line_range ? (adj % hdr.line_range) : 0);
            line = static_cast<uint32_t>(static_cast<int64_t>(line) + l_inc);
            if (emit_row(false)) return true;
        }
    }
    return false;
}

inline bool find_elf_debug_sections(const uint8_t *base,
                                    size_t file_size,
                                    DwarfDebugSections &secs,
                                    bool &is_dyn) {
    if (file_size < sizeof(Elf64_Ehdr)) return false;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(base);
    if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_shoff == 0 || ehdr->e_shstrndx >= ehdr->e_shnum) {
        return false;
    }
    if (ehdr->e_shoff + static_cast<uint64_t>(ehdr->e_shnum) * sizeof(Elf64_Shdr) > file_size) {
        return false;
    }
    is_dyn = (ehdr->e_type == ET_DYN);
    const auto *shdrs = reinterpret_cast<const Elf64_Shdr *>(base + ehdr->e_shoff);
    if (shdrs[ehdr->e_shstrndx].sh_offset >= file_size) return false;
    const char *shstr = reinterpret_cast<const char *>(base + shdrs[ehdr->e_shstrndx].sh_offset);

    for (uint16_t i = 0; i < ehdr->e_shnum; ++i) {
        if (shdrs[i].sh_offset + shdrs[i].sh_size > file_size) continue;
        const char *name = shstr + shdrs[i].sh_name;
        if (std::strcmp(name, ".debug_line") == 0) {
            secs.debug_line = base + shdrs[i].sh_offset;
            secs.debug_line_len = shdrs[i].sh_size;
        } else if (std::strcmp(name, ".debug_str") == 0) {
            secs.debug_str = base + shdrs[i].sh_offset;
            secs.debug_str_len = shdrs[i].sh_size;
        } else if (std::strcmp(name, ".debug_line_str") == 0) {
            secs.debug_line_str = base + shdrs[i].sh_offset;
            secs.debug_line_str_len = shdrs[i].sh_size;
        }
    }
    return secs.debug_line != nullptr && secs.debug_line_len > 0;
}

} // namespace detail

/**
 * Searches raw `.debug_line` bytes for the line-table row covering `target_addr`.
 * Async-signal-safe and allocation-free.
 */
inline bool resolve_in_debug_line(const uint8_t *sec, size_t sec_len,
                                  const uint8_t *debug_str, size_t debug_str_len,
                                  const uint8_t *debug_line_str, size_t debug_line_str_len,
                                  uint64_t target_addr, LineResult &out) {
    detail::DwarfDebugSections secs{
        sec, sec_len, debug_str, debug_str_len, debug_line_str, debug_line_str_len};
    const uint8_t *p = sec;
    const uint8_t *sec_end = sec + sec_len;

    while (p + 4 <= sec_end) {
        detail::DwarfLineHeader hdr{};
        if (!detail::parse_line_header(p, sec_end, hdr)) {
            if (hdr.unit_end && hdr.unit_end > p && hdr.unit_end <= sec_end) {
                p = hdr.unit_end;
                continue;
            }
            break;
        }

        detail::DwarfFileTable ft{};
        if (hdr.version <= 4) {
            detail::parse_v4_file_table(p, hdr.prog_start, ft);
        } else {
            detail::parse_v5_entry_table(p, hdr.prog_start, hdr.is64, secs, false, ft);
            detail::parse_v5_entry_table(p, hdr.prog_start, hdr.is64, secs, true, ft);
        }

        if (detail::execute_line_program(hdr, ft, target_addr, out)) {
            return true;
        }
        p = hdr.unit_end;
    }
    return false;
}

/**
 * Resolves a runtime host instruction pointer (`host_pc`) via `dladdr` and an
 * on-disk read-only `mmap` of its ELF `.debug_line` section.
 */
inline LineResult resolve_host_pc(void *host_pc) {
    LineResult res;
    if (!host_pc) return res;

    Dl_info dli{};
    if (!dladdr(host_pc, &dli) || !dli.dli_fname) return res;

    uint64_t rel_addr = reinterpret_cast<uintptr_t>(host_pc) - reinterpret_cast<uintptr_t>(dli.dli_fbase);
    int fd = ::open(dli.dli_fname, O_RDONLY);
    if (fd < 0) fd = ::open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return res;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(Elf64_Ehdr))) {
        ::close(fd);
        return res;
    }

    size_t file_size = static_cast<size_t>(st.st_size);
    void *map = ::mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED) return res;

    detail::DwarfDebugSections secs{};
    bool is_dyn = false;
    if (detail::find_elf_debug_sections(static_cast<const uint8_t *>(map), file_size, secs, is_dyn)) {
        uint64_t query_addr = is_dyn ? rel_addr : reinterpret_cast<uintptr_t>(host_pc);
        resolve_in_debug_line(secs.debug_line, secs.debug_line_len,
                              secs.debug_str, secs.debug_str_len,
                              secs.debug_line_str, secs.debug_line_str_len,
                              query_addr, res);
    }

    ::munmap(map, file_size);
    return res;
}

} // namespace aot_debug_line
