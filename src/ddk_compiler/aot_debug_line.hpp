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

// Async-signal-safe, malloc-free in-process DWARF v2-v5 .debug_line resolver
// for crash backtraces. Resolves a runtime PC in the current executable/DSO
// back to either a lifted DWARF source location (file:line) or a synthetic
// guest RVA emitted by bionic2llvm (file="libGLES_mali.so", line=<guest_rva>).
namespace aot_debug_line {

struct LineResult {
    bool     found = false;
    char     file[256] = {};
    uint32_t line = 0;
    uint32_t column = 0;
    bool     is_guest_rva = false;
    uint64_t guest_rva = 0;
};

static inline uint64_t read_uleb128(const uint8_t*& p, const uint8_t* end) {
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

static inline int64_t read_sleb128(const uint8_t*& p, const uint8_t* end) {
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

static inline uint16_t read_u16(const uint8_t*& p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    p += 2;
    return v;
}

static inline uint32_t read_u32(const uint8_t*& p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    p += 4;
    return v;
}

static inline uint64_t read_u64(const uint8_t*& p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    p += 8;
    return v;
}

static inline bool is_synthetic_so_name(const char* f) {
    if (!f || !f[0]) return false;
    if (std::strcmp(f, "libGLES_mali.so") == 0 ||
        std::strcmp(f, "libc++_shared.so") == 0) {
        return true;
    }
    size_t len = std::strlen(f);
    return len > 3 && std::strcmp(f + len - 3, ".so") == 0;
}

static inline const char* safe_cstr_at(const uint8_t* sec, size_t sec_len, uint64_t off) {
    if (!sec || off >= sec_len) return "";
    return reinterpret_cast<const char*>(sec + off);
}

static inline bool resolve_in_debug_line(const uint8_t* sec, size_t sec_len,
                                         const uint8_t* debug_str, size_t debug_str_len,
                                         const uint8_t* debug_line_str, size_t debug_line_str_len,
                                         uint64_t target_addr, LineResult& out) {
    constexpr size_t kMaxFiles = 1024;
    constexpr size_t kMaxFormats = 16;
    const uint8_t* p = sec;
    const uint8_t* sec_end = sec + sec_len;

    while (p + 4 <= sec_end) {
        uint64_t unit_len = read_u32(p);
        bool is64 = false;
        if (unit_len == 0xFFFFFFFFU) {
            if (p + 8 > sec_end) break;
            unit_len = read_u64(p);
            is64 = true;
        }
        if (unit_len == 0 || p + unit_len > sec_end) break;
        const uint8_t* unit_end = p + unit_len;

        if (p + 2 > unit_end) { p = unit_end; continue; }
        uint16_t version = read_u16(p);
        if (version < 2 || version > 5) { p = unit_end; continue; }

        uint8_t addr_size = 8;
        if (version >= 5) {
            if (p + 2 > unit_end) { p = unit_end; continue; }
            addr_size = *p++;
            (void)*p++; // segment_selector_size
        }

        uint64_t header_len = 0;
        if (is64) {
            if (p + 8 > unit_end) { p = unit_end; continue; }
            header_len = read_u64(p);
        } else {
            if (p + 4 > unit_end) { p = unit_end; continue; }
            header_len = read_u32(p);
        }
        if (p + header_len > unit_end) { p = unit_end; continue; }
        const uint8_t* prog_start = p + header_len;

        if (p + 5 > prog_start) { p = unit_end; continue; }
        uint8_t min_inst_len = *p++;
        uint8_t max_ops_per_inst = (version >= 4) ? *p++ : 1;
        if (max_ops_per_inst == 0) max_ops_per_inst = 1;
        uint8_t default_is_stmt = *p++;
        (void)default_is_stmt;
        int8_t line_base = static_cast<int8_t>(*p++);
        uint8_t line_range = *p++;
        uint8_t opcode_base = *p++;
        if (p + (opcode_base > 0 ? opcode_base - 1 : 0) > prog_start) {
            p = unit_end;
            continue;
        }
        uint8_t std_op_lens[64] = {};
        for (uint8_t i = 1; i < opcode_base; ++i) {
            uint8_t v = *p++;
            if (i < 64) std_op_lens[i] = v;
        }

        const char* files[kMaxFiles] = {};
        size_t num_files = 0;
        if (version <= 4) {
            while (p < prog_start && *p != 0) {
                while (p < prog_start && *p != 0) p++;
                if (p < prog_start) p++;
            }
            if (p < prog_start) p++;
            files[num_files++] = ""; // 1-indexed in DWARF v2-v4
            while (p < prog_start && *p != 0) {
                const char* fn = reinterpret_cast<const char*>(p);
                while (p < prog_start && *p != 0) p++;
                if (num_files < kMaxFiles) files[num_files++] = fn;
                if (p < prog_start) p++;
                read_uleb128(p, prog_start); // dir_idx
                read_uleb128(p, prog_start); // mtime
                read_uleb128(p, prog_start); // size
            }
        } else {
            auto parse_v5_table = [&](bool capture_paths) {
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
                    const char* path = "";
                    for (size_t fi = 0; fi < saved_fmts && p <= prog_start; ++fi) {
                        uint64_t ct = ct_arr[fi], fm = fm_arr[fi];
                        if (fm == 0x08 /* DW_FORM_string */) {
                            const char* s = reinterpret_cast<const char*>(p);
                            while (p < prog_start && *p != 0) p++;
                            if (ct == 1 /* DW_LNCT_path */) path = s;
                            if (p < prog_start) p++;
                        } else if (fm == 0x0b /* data1 */) {
                            p += (p + 1 <= prog_start) ? 1 : 0;
                        } else if (fm == 0x05 /* data2 */) {
                            p += (p + 2 <= prog_start) ? 2 : 0;
                        } else if (fm == 0x06 /* data4 */) {
                            p += (p + 4 <= prog_start) ? 4 : 0;
                        } else if (fm == 0x0e /* DW_FORM_strp */ || fm == 0x1f /* DW_FORM_line_strp */) {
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
                                    ? safe_cstr_at(debug_line_str, debug_line_str_len, off)
                                    : safe_cstr_at(debug_str, debug_str_len, off);
                            }
                        } else if (fm == 0x07 /* data8 */) {
                            p += (p + 8 <= prog_start) ? 8 : 0;
                        } else if (fm == 0x0f /* udata */) {
                            read_uleb128(p, prog_start);
                        } else if (fm == 0x1e /* data16 */) {
                            p += (p + 16 <= prog_start) ? 16 : 0;
                        } else {
                            p = prog_start;
                            break;
                        }
                    }
                    if (capture_paths && num_files < kMaxFiles) {
                        files[num_files++] = path;
                    }
                }
            };
            parse_v5_table(false);
            parse_v5_table(true);
        }

        // Execute line number state machine.
        p = prog_start;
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

        auto emit_row = [&](bool is_end_seq) -> bool {
            if (has_prev && target_addr >= prev_addr && target_addr < address) {
                out.found = true;
                out.line = prev_line;
                out.column = prev_col;
                const char* fname = (prev_file < num_files && files[prev_file]) ? files[prev_file] : "";
                std::snprintf(out.file, sizeof(out.file), "%s", fname);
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

        while (p < unit_end) {
            uint8_t op = *p++;
            if (op == 0) {
                uint64_t ext_len = read_uleb128(p, unit_end);
                if (p + ext_len > unit_end) break;
                const uint8_t* ext_end = p + ext_len;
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
                        if (addr_size == 8 && p + 8 <= ext_end) address = read_u64(p);
                        else if (addr_size == 4 && p + 4 <= ext_end) address = read_u32(p);
                        op_index = 0;
                    } else if (sub == 3 /* DW_LNE_define_file */) {
                        const char* fn = reinterpret_cast<const char*>(p);
                        while (p < ext_end && *p != 0) p++;
                        if (num_files < kMaxFiles) files[num_files++] = fn;
                        if (p < ext_end) p++;
                        read_uleb128(p, ext_end);
                        read_uleb128(p, ext_end);
                        read_uleb128(p, ext_end);
                    }
                }
                p = ext_end;
            } else if (op < opcode_base) {
                switch (op) {
                    case 1: /* DW_LNS_copy */
                        if (emit_row(false)) return true;
                        break;
                    case 2: /* DW_LNS_advance_pc */ {
                        uint64_t adv = read_uleb128(p, unit_end);
                        address += min_inst_len * ((op_index + adv) / max_ops_per_inst);
                        op_index = (op_index + adv) % max_ops_per_inst;
                        break;
                    }
                    case 3: /* DW_LNS_advance_line */
                        line = static_cast<uint32_t>(static_cast<int64_t>(line) + read_sleb128(p, unit_end));
                        break;
                    case 4: /* DW_LNS_set_file */
                        file_idx = static_cast<uint32_t>(read_uleb128(p, unit_end));
                        break;
                    case 5: /* DW_LNS_set_column */
                        column = static_cast<uint32_t>(read_uleb128(p, unit_end));
                        break;
                    case 6: /* DW_LNS_negate_stmt */
                    case 7: /* DW_LNS_set_basic_block */
                        break;
                    case 8: /* DW_LNS_const_add_pc */ {
                        uint64_t adv = line_range ? ((255U - opcode_base) / line_range) : 0;
                        address += min_inst_len * ((op_index + adv) / max_ops_per_inst);
                        op_index = (op_index + adv) % max_ops_per_inst;
                        break;
                    }
                    case 9: /* DW_LNS_fixed_advance_pc */
                        if (p + 2 <= unit_end) address += read_u16(p);
                        op_index = 0;
                        break;
                    case 10: /* DW_LNS_set_prologue_end */
                    case 11: /* DW_LNS_set_epilogue_begin */
                        break;
                    case 12: /* DW_LNS_set_isa */
                        read_uleb128(p, unit_end);
                        break;
                    default: {
                        uint8_t n = (op < 64) ? std_op_lens[op] : 0;
                        for (uint8_t a = 0; a < n; ++a) read_uleb128(p, unit_end);
                        break;
                    }
                }
            } else {
                uint8_t adj = static_cast<uint8_t>(op - opcode_base);
                uint64_t op_adv = line_range ? (adj / line_range) : 0;
                address += min_inst_len * ((op_index + op_adv) / max_ops_per_inst);
                op_index = (op_index + op_adv) % max_ops_per_inst;
                int64_t l_inc = static_cast<int64_t>(line_base) + static_cast<int64_t>(line_range ? (adj % line_range) : 0);
                line = static_cast<uint32_t>(static_cast<int64_t>(line) + l_inc);
                if (emit_row(false)) return true;
            }
        }
        p = unit_end;
    }
    return false;
}

static inline LineResult resolve_host_pc(void* host_pc) {
    LineResult res;
    if (!host_pc) return res;
    Dl_info dli{};
    if (!dladdr(host_pc, &dli) || !dli.dli_fname) return res;

    uint64_t rel_addr = reinterpret_cast<uintptr_t>(host_pc) - reinterpret_cast<uintptr_t>(dli.dli_fbase);
    const char* path = dli.dli_fname;
    int fd = open(path, O_RDONLY);
    if (fd < 0) fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0) return res;

    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(Elf64_Ehdr))) {
        close(fd);
        return res;
    }
    void* map = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return res;

    const auto* base = static_cast<const uint8_t*>(map);
    const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) == 0 && ehdr->e_shoff != 0 &&
        ehdr->e_shstrndx < ehdr->e_shnum) {
        const auto* shdrs = reinterpret_cast<const Elf64_Shdr*>(base + ehdr->e_shoff);
        const char* shstr = reinterpret_cast<const char*>(base + shdrs[ehdr->e_shstrndx].sh_offset);
        uint64_t query_addr = (ehdr->e_type == ET_DYN) ? rel_addr : reinterpret_cast<uintptr_t>(host_pc);

        const uint8_t* debug_line = nullptr;
        size_t debug_line_len = 0;
        const uint8_t* debug_str = nullptr;
        size_t debug_str_len = 0;
        const uint8_t* debug_line_str = nullptr;
        size_t debug_line_str_len = 0;

        for (uint16_t i = 0; i < ehdr->e_shnum; ++i) {
            if (shdrs[i].sh_offset + shdrs[i].sh_size > static_cast<uint64_t>(st.st_size)) continue;
            const char* name = shstr + shdrs[i].sh_name;
            if (std::strcmp(name, ".debug_line") == 0) {
                debug_line = base + shdrs[i].sh_offset;
                debug_line_len = shdrs[i].sh_size;
            } else if (std::strcmp(name, ".debug_str") == 0) {
                debug_str = base + shdrs[i].sh_offset;
                debug_str_len = shdrs[i].sh_size;
            } else if (std::strcmp(name, ".debug_line_str") == 0) {
                debug_line_str = base + shdrs[i].sh_offset;
                debug_line_str_len = shdrs[i].sh_size;
            }
        }
        if (debug_line && debug_line_len > 0) {
            resolve_in_debug_line(debug_line, debug_line_len,
                                  debug_str, debug_str_len,
                                  debug_line_str, debug_line_str_len,
                                  query_addr, res);
        }
    }
    munmap(map, static_cast<size_t>(st.st_size));
    return res;
}

} // namespace aot_debug_line
