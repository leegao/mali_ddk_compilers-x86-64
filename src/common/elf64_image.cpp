#include "elf64_image.hpp"
#include "leb128.hpp"

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <fstream>

#ifndef DT_RELR
#define DT_RELR 36
#endif
#ifndef DT_RELRSZ
#define DT_RELRSZ 35
#endif
#ifndef DT_ANDROID_RELA
#define DT_ANDROID_RELA 0x60000011
#endif
#ifndef DT_ANDROID_RELASZ
#define DT_ANDROID_RELASZ 0x60000012
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE 1027
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif

namespace mali_bionic::elf {

namespace {

inline uint64_t readU64LE(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void writeU64LE(uint8_t* p, uint64_t v) {
    std::memcpy(p, &v, sizeof(v));
}

inline int64_t readSLEB128(const uint8_t* data, size_t size, size_t& pos) {
    return ::mali_bionic::readSleb128(data, size, pos);
}

std::string bytesToHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(len * 2, '0');
    for (size_t i = 0; i < len; ++i) {
        out[2 * i] = kHex[(data[i] >> 4) & 0xfU];
        out[2 * i + 1] = kHex[data[i] & 0xfU];
    }
    return out;
}

void parseAndroidAps2Rela(const uint8_t* data, size_t size,
                          Elf64Image& out,
                          const Elf64_Sym* dynsym, size_t dynsym_count,
                          const char* dynstr, size_t dynstr_sz) {
    if (size < 4 || std::memcmp(data, "APS2", 4) != 0) return;
    size_t pos = 4;
    int64_t num_relocs = readSLEB128(data, size, pos);
    int64_t r_offset = readSLEB128(data, size, pos);
    int64_t r_info = 0;
    int64_t r_addend = 0;

    static constexpr int64_t kGroupedByInfo = 1;
    static constexpr int64_t kGroupedByOffsetDelta = 2;
    static constexpr int64_t kGroupedByAddend = 4;
    static constexpr int64_t kGroupHasAddend = 8;

    auto applyReloc = [&](uint64_t off, uint64_t info, int64_t addend) {
        const uint32_t rtype = static_cast<uint32_t>(ELF64_R_TYPE(info));
        const uint32_t rsym = static_cast<uint32_t>(ELF64_R_SYM(info));
        if (rtype == R_AARCH64_RELATIVE) {
            if (off + 8 <= out.elf.size()) {
                uint64_t val = static_cast<uint64_t>(addend);
                writeU64LE(out.elf.data() + off, val);
                out.relocated_data_slots.insert(off);
            }
        } else if (rtype == R_AARCH64_GLOB_DAT && dynsym && dynstr && rsym < dynsym_count) {
            uint32_t st_name = dynsym[rsym].st_name;
            if (st_name < dynstr_sz) {
                out.glob_dat_relocs.push_back({off, std::string(dynstr + st_name)});
            }
        } else if (rtype == R_AARCH64_JUMP_SLOT && dynsym && dynstr && rsym < dynsym_count) {
            uint32_t st_name = dynsym[rsym].st_name;
            if (st_name < dynstr_sz) {
                out.plt_map[off] = std::string(dynstr + st_name);
            }
        }
    };

    int64_t processed = 0;
    while (processed < num_relocs && pos < size) {
        int64_t group_size = readSLEB128(data, size, pos);
        int64_t group_flags = readSLEB128(data, size, pos);
        int64_t group_offset_delta = 0;
        if (group_flags & kGroupedByOffsetDelta) {
            group_offset_delta = readSLEB128(data, size, pos);
        }
        if (group_flags & kGroupedByInfo) {
            r_info = readSLEB128(data, size, pos);
        }
        if ((group_flags & kGroupHasAddend) && (group_flags & kGroupedByAddend)) {
            r_addend += readSLEB128(data, size, pos);
        } else if (!(group_flags & kGroupHasAddend)) {
            r_addend = 0;
        }
        for (int64_t i = 0; i < group_size && processed < num_relocs && pos <= size; ++i, ++processed) {
            if (group_flags & kGroupedByOffsetDelta) {
                r_offset += group_offset_delta;
            } else {
                r_offset += readSLEB128(data, size, pos);
            }
            if (!(group_flags & kGroupedByInfo)) {
                r_info = readSLEB128(data, size, pos);
            }
            if ((group_flags & kGroupHasAddend) && !(group_flags & kGroupedByAddend)) {
                r_addend += readSLEB128(data, size, pos);
            }
            applyReloc(static_cast<uint64_t>(r_offset), static_cast<uint64_t>(r_info), r_addend);
        }
    }
}

} // namespace

bool Elf64Image::loadFromFile(const std::string& path, Elf64Image& out, std::string& err) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) {
        err = "cannot open ELF file: " + path;
        return false;
    }
    const std::streamsize sz = f.tellg();
    if (sz < static_cast<std::streamsize>(sizeof(Elf64_Ehdr))) {
        err = "ELF file too small: " + path;
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) {
        err = "failed to read ELF file: " + path;
        return false;
    }
    return loadFromMemory(buf, out, err);
}

bool Elf64Image::loadFromMemory(std::span<const uint8_t> file_bytes, Elf64Image& out, std::string& err) {
    out = Elf64Image{};
    if (file_bytes.size() < sizeof(Elf64_Ehdr)) {
        err = "buffer smaller than Elf64_Ehdr";
        return false;
    }
    Elf64_Ehdr ehdr{};
    std::memcpy(&ehdr, file_bytes.data(), sizeof(ehdr));
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 || ehdr.e_ident[EI_CLASS] != ELFCLASS64) {
        err = "not a 64-bit ELF image";
        return false;
    }
    if (ehdr.e_phoff + static_cast<uint64_t>(ehdr.e_phnum) * ehdr.e_phentsize > file_bytes.size()) {
        err = "program header table out of bounds";
        return false;
    }

    // 1. Compute linear VA extent from PT_LOAD segments and extract GNU Build-ID from PT_NOTE.
    uint64_t max_end = 0;
    uint64_t dyn_off = 0, dyn_sz = 0;
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        Elf64_Phdr ph{};
        std::memcpy(&ph, file_bytes.data() + ehdr.e_phoff + static_cast<size_t>(i) * ehdr.e_phentsize, sizeof(ph));
        if (ph.p_type == PT_LOAD) {
            max_end = std::max(max_end, ph.p_vaddr + ph.p_memsz);
        } else if (ph.p_type == PT_DYNAMIC) {
            dyn_off = ph.p_offset;
            dyn_sz = ph.p_filesz;
        } else if (ph.p_type == PT_NOTE && out.build_id_hex.empty() &&
                   ph.p_offset + ph.p_filesz <= file_bytes.size()) {
            size_t off = ph.p_offset;
            const size_t end = ph.p_offset + ph.p_filesz;
            while (off + sizeof(Elf64_Nhdr) <= end) {
                Elf64_Nhdr nh{};
                std::memcpy(&nh, file_bytes.data() + off, sizeof(nh));
                off += sizeof(Elf64_Nhdr);
                const size_t n_al = (nh.n_namesz + 3U) & ~size_t{3U};
                const size_t d_al = (nh.n_descsz + 3U) & ~size_t{3U};
                if (off + n_al + d_al > end) break;
                if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                    std::memcmp(file_bytes.data() + off, "GNU\0", 4) == 0 && nh.n_descsz > 0) {
                    out.build_id_hex = bytesToHex(file_bytes.data() + off + n_al, nh.n_descsz);
                    break;
                }
                off += n_al + d_al;
            }
        }
    }
    if (max_end == 0) {
        err = "no PT_LOAD segments found";
        return false;
    }

    // 2. Map PT_LOAD segments into linear guest RVA buffer.
    out.elf.assign(static_cast<size_t>(max_end), 0);
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        Elf64_Phdr ph{};
        std::memcpy(&ph, file_bytes.data() + ehdr.e_phoff + static_cast<size_t>(i) * ehdr.e_phentsize, sizeof(ph));
        if (ph.p_type == PT_LOAD && ph.p_filesz > 0 &&
            ph.p_offset + ph.p_filesz <= file_bytes.size() &&
            ph.p_vaddr + ph.p_filesz <= out.elf.size()) {
            std::memcpy(out.elf.data() + ph.p_vaddr, file_bytes.data() + ph.p_offset, ph.p_filesz);
        }
    }

    // 3. Parse section headers for .text, .rodata, .data.rel.ro, .dynsym, .dynstr.
    const Elf64_Sym* dynsym = nullptr;
    size_t dynsym_count = 0;
    const char* dynstr = nullptr;
    size_t dynstr_sz = 0;

    if (ehdr.e_shoff != 0 && ehdr.e_shnum > 0 &&
        ehdr.e_shoff + static_cast<uint64_t>(ehdr.e_shnum) * ehdr.e_shentsize <= file_bytes.size() &&
        ehdr.e_shstrndx < ehdr.e_shnum) {
        Elf64_Shdr shstr_hdr{};
        std::memcpy(&shstr_hdr,
                    file_bytes.data() + ehdr.e_shoff + static_cast<size_t>(ehdr.e_shstrndx) * ehdr.e_shentsize,
                    sizeof(shstr_hdr));
        const char* shstrtab = (shstr_hdr.sh_offset + shstr_hdr.sh_size <= file_bytes.size())
                                   ? reinterpret_cast<const char*>(file_bytes.data() + shstr_hdr.sh_offset)
                                   : nullptr;

        for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
            Elf64_Shdr sh{};
            std::memcpy(&sh, file_bytes.data() + ehdr.e_shoff + static_cast<size_t>(i) * ehdr.e_shentsize, sizeof(sh));
            std::string sname;
            if (shstrtab && sh.sh_name < shstr_hdr.sh_size) {
                sname = shstrtab + sh.sh_name;
            }
            if (!sname.empty()) {
                out.sections[sname] = Elf64SectionInfo{sh.sh_addr, sh.sh_size, sh.sh_offset, sh.sh_type, sh.sh_flags};
            }
            if (sname == ".text") {
                out.text_start = sh.sh_addr;
                out.text_end = sh.sh_addr + sh.sh_size;
            } else if (sh.sh_type == SHT_DYNSYM && sh.sh_offset + sh.sh_size <= file_bytes.size()) {
                dynsym = reinterpret_cast<const Elf64_Sym*>(file_bytes.data() + sh.sh_offset);
                dynsym_count = sh.sh_size / sizeof(Elf64_Sym);
                if (sh.sh_link < ehdr.e_shnum) {
                    Elf64_Shdr str_sh{};
                    std::memcpy(&str_sh,
                                file_bytes.data() + ehdr.e_shoff + static_cast<size_t>(sh.sh_link) * ehdr.e_shentsize,
                                sizeof(str_sh));
                    if (str_sh.sh_offset + str_sh.sh_size <= file_bytes.size()) {
                        dynstr = reinterpret_cast<const char*>(file_bytes.data() + str_sh.sh_offset);
                        dynstr_sz = str_sh.sh_size;
                    }
                }
            }
        }
    }

    if (dynsym && dynstr) {
        for (size_t i = 0; i < dynsym_count; ++i) {
            const Elf64_Sym& sym = dynsym[i];
            if (sym.st_value == 0 || sym.st_shndx == SHN_UNDEF || sym.st_name >= dynstr_sz) continue;
            const char* name = dynstr + sym.st_name;
            if (!name[0]) continue;
            out.addr_by_name[name] = sym.st_value;
            if (std::strcmp(name, "HMI") == 0) {
                out.hmi_rva = sym.st_value;
            }
        }
    }

    // 4. Parse PT_DYNAMIC relocations (DT_RELA, DT_JMPREL, DT_RELR, DT_ANDROID_RELA).
    if (dyn_off != 0 && dyn_off + dyn_sz <= file_bytes.size()) {
        uint64_t rela_va = 0, rela_sz = 0;
        uint64_t jmprel_va = 0, jmprel_sz = 0;
        uint64_t relr_va = 0, relr_sz = 0;
        uint64_t android_rela_va = 0, android_rela_sz = 0;

        for (size_t off = 0; off + sizeof(Elf64_Dyn) <= dyn_sz; off += sizeof(Elf64_Dyn)) {
            Elf64_Dyn d{};
            std::memcpy(&d, file_bytes.data() + dyn_off + off, sizeof(d));
            if (d.d_tag == DT_NULL) break;
            switch (d.d_tag) {
                case DT_RELA: rela_va = d.d_un.d_ptr; break;
                case DT_RELASZ: rela_sz = d.d_un.d_val; break;
                case DT_JMPREL: jmprel_va = d.d_un.d_ptr; break;
                case DT_PLTRELSZ: jmprel_sz = d.d_un.d_val; break;
                case DT_RELR:
                case 0x6fffe000: // DT_ANDROID_RELR
                    relr_va = d.d_un.d_ptr; break;
                case DT_RELRSZ:
                case 0x6fffe001: // DT_ANDROID_RELRSZ
                    relr_sz = d.d_un.d_val; break;
                case DT_ANDROID_RELA: android_rela_va = d.d_un.d_ptr; break;
                case DT_ANDROID_RELASZ: android_rela_sz = d.d_un.d_val; break;
                default: break;
            }
        }

        auto processRelaTable = [&](uint64_t tbl_va, uint64_t tbl_sz) {
            if (tbl_va == 0 || tbl_sz == 0 || tbl_va + tbl_sz > out.elf.size()) return;
            for (uint64_t off = 0; off + sizeof(Elf64_Rela) <= tbl_sz; off += sizeof(Elf64_Rela)) {
                Elf64_Rela r{};
                std::memcpy(&r, out.elf.data() + tbl_va + off, sizeof(r));
                const uint32_t rtype = static_cast<uint32_t>(ELF64_R_TYPE(r.r_info));
                const uint32_t rsym = static_cast<uint32_t>(ELF64_R_SYM(r.r_info));
                if (rtype == R_AARCH64_RELATIVE) {
                    if (r.r_offset + 8 <= out.elf.size()) {
                        uint64_t val = static_cast<uint64_t>(r.r_addend);
                        writeU64LE(out.elf.data() + r.r_offset, val);
                        out.relocated_data_slots.insert(r.r_offset);
                    }
                } else if (rtype == R_AARCH64_GLOB_DAT && dynsym && dynstr && rsym < dynsym_count) {
                    uint32_t st_name = dynsym[rsym].st_name;
                    if (st_name < dynstr_sz) {
                        out.glob_dat_relocs.push_back({r.r_offset, std::string(dynstr + st_name)});
                    }
                } else if (rtype == R_AARCH64_JUMP_SLOT && dynsym && dynstr && rsym < dynsym_count) {
                    uint32_t st_name = dynsym[rsym].st_name;
                    if (st_name < dynstr_sz) {
                        out.plt_map[r.r_offset] = std::string(dynstr + st_name);
                    }
                }
            }
        };

        processRelaTable(rela_va, rela_sz);
        processRelaTable(jmprel_va, jmprel_sz);

        if (relr_va != 0 && relr_sz != 0 && relr_va + relr_sz <= out.elf.size()) {
            uint64_t where = 0;
            for (uint64_t off = 0; off + 8 <= relr_sz; off += 8) {
                uint64_t entry = readU64LE(out.elf.data() + relr_va + off);
                if ((entry & 1ULL) == 0) {
                    where = entry;
                    if (where + 8 <= out.elf.size()) {
                        uint64_t val = readU64LE(out.elf.data() + where);
                        out.relocated_data_slots.insert(where);
                    }
                    where += 8;
                } else {
                    for (uint64_t bit = 1; bit < 64; ++bit) {
                        if (entry & (1ULL << bit)) {
                            uint64_t slot = where + (bit - 1) * 8;
                            if (slot + 8 <= out.elf.size()) {
                                uint64_t val = readU64LE(out.elf.data() + slot);
                                out.relocated_data_slots.insert(slot);
                            }
                        }
                    }
                    where += 63 * 8;
                }
            }
        }

        if (android_rela_va != 0 && android_rela_sz != 0 &&
            android_rela_va + android_rela_sz <= out.elf.size()) {
            parseAndroidAps2Rela(out.elf.data() + android_rela_va, android_rela_sz,
                                 out, dynsym, dynsym_count, dynstr, dynstr_sz);
        }
    }

    return true;
}

bool Elf64Image::rvaToOffset(uint64_t rva, size_t& out_off) const {
    if (rva >= elf.size()) return false;
    out_off = static_cast<size_t>(rva);
    return true;
}

bool Elf64Image::readU64AtRva(uint64_t rva, uint64_t& out_val) const {
    if (rva + 8 > elf.size()) return false;
    out_val = readU64LE(elf.data() + rva);
    return true;
}

bool Elf64Image::findDynamicSymbol(std::string_view name, uint64_t& out_rva) const {
    auto it = addr_by_name.find(std::string(name));
    if (it == addr_by_name.end()) return false;
    out_rva = it->second;
    return true;
}

bool discoverMaliHalEntries(const Elf64Image& img, MaliHalDiscovery& out) {
    out = MaliHalDiscovery{};
    out.hmi_rva = img.hmi_rva;

    auto isCodeRva = [&](uint64_t rva) -> bool {
        return rva != 0 && (rva & 3ULL) == 0 && rva >= img.text_start && rva < img.text_end;
    };

    // 1. Discover HMI->methods->open
    if (img.hmi_rva != 0 && img.hmi_rva + 40 <= img.elf.size()) {
        uint64_t methods_ptr = 0;
        if (img.readU64AtRva(img.hmi_rva + 32, methods_ptr)) {
            methods_ptr &= 0xFFFFFFFFFFFFULL;
            uint64_t open_fn = 0;
            if (methods_ptr != 0 && img.readU64AtRva(methods_ptr, open_fn)) {
                open_fn &= 0xFFFFFFFFFFFFULL;
                if (isCodeRva(open_fn)) out.open_fn_rva = open_fn;
            }
        }
    }

    // 2. Discover .data.rel.ro Vulkan ICD dispatch table anchored on "vkCreateInstance"
    auto ro_it = img.sections.find(".rodata");
    auto relro_it = img.sections.find(".data.rel.ro");
    if (ro_it == img.sections.end() || relro_it == img.sections.end()) {
        return out.open_fn_rva != 0;
    }
    const auto ro = ro_it->second;
    const auto relro = relro_it->second;

    const char* anchor = "vkCreateInstance";
    const size_t alen = std::strlen(anchor);
    uint64_t anchor_va = 0;
    for (uint64_t off = 0; off + alen + 1 <= ro.size; ++off) {
        if ((off == 0 || img.elf[ro.addr + off - 1] == 0) &&
            std::memcmp(&img.elf[ro.addr + off], anchor, alen + 1) == 0) {
            anchor_va = ro.addr + off;
            break;
        }
    }
    if (anchor_va == 0) return out.open_fn_rva != 0;

    for (uint64_t pos = relro.addr; pos + 64 <= relro.addr + relro.size; pos += 8) {
        uint64_t val = readU64LE(img.elf.data() + pos) & 0xFFFFFFFFFFFFULL;
        if (val != anchor_va) continue;
        for (uint64_t stride : {40ULL, 48ULL, 56ULL, 64ULL}) {
            if (pos + stride + 8 > relro.addr + relro.size) continue;
            uint64_t nxt = readU64LE(img.elf.data() + pos + stride) & 0xFFFFFFFFFFFFULL;
            if (nxt >= ro.addr && nxt + 2 < ro.addr + ro.size &&
                img.elf[nxt] == 'v' && img.elf[nxt + 1] == 'k') {
                uint64_t start = pos;
                while (start >= relro.addr + stride) {
                    uint64_t p = readU64LE(img.elf.data() + start - stride) & 0xFFFFFFFFFFFFULL;
                    if (p >= ro.addr && p + 2 < ro.addr + ro.size &&
                        img.elf[p] == 'v' && img.elf[p + 1] == 'k') {
                        start -= stride;
                    } else {
                        break;
                    }
                }
                uint64_t end = pos;
                while (end + stride < relro.addr + relro.size) {
                    uint64_t p = readU64LE(img.elf.data() + end + stride) & 0xFFFFFFFFFFFFULL;
                    if (p >= ro.addr && p + 2 < ro.addr + ro.size &&
                        img.elf[p] == 'v' && img.elf[p + 1] == 'k') {
                        end += stride;
                    } else {
                        break;
                    }
                }
                out.vk_dispatch_table_rva = start;
                out.vk_dispatch_table_stride = stride;
                out.vk_dispatch_table_count = (end - start) / stride + 1;
                for (uint64_t idx = 0; idx < out.vk_dispatch_table_count; ++idx) {
                    uint64_t epos = start + idx * stride;
                    uint64_t s_va = readU64LE(img.elf.data() + epos) & 0xFFFFFFFFFFFFULL;
                    if (s_va >= ro.addr && s_va < ro.addr + ro.size) {
                        std::string vname(reinterpret_cast<const char*>(&img.elf[s_va]));
                        uint64_t c40 = (stride >= 48 && epos + 48 <= img.elf.size())
                                           ? (readU64LE(img.elf.data() + epos + 40) & 0xFFFFFFFFFFFFULL)
                                           : 0ULL;
                        uint64_t c32 = (epos + 40 <= img.elf.size())
                                           ? (readU64LE(img.elf.data() + epos + 32) & 0xFFFFFFFFFFFFULL)
                                           : 0ULL;
                        uint64_t fva = 0;
                        if (isCodeRva(c40)) fva = c40;
                        else if (isCodeRva(c32)) fva = c32;
                        if (fva != 0 && !vname.empty()) {
                            out.vk_dispatch_entries.emplace_back(std::move(vname), fva);
                        }
                    }
                }
                return !out.vk_dispatch_entries.empty();
            }
        }
        break;
    }
    return !out.vk_dispatch_entries.empty() || out.open_fn_rva != 0;
}


namespace {

bool scanNoteBufferForBuildId(const uint8_t* buf, size_t len, std::string& out_hex) {
    static constexpr char kHex[] = "0123456789abcdef";
    size_t off = 0;
    while (off + sizeof(Elf64_Nhdr) <= len) {
        Elf64_Nhdr nhdr{};
        std::memcpy(&nhdr, buf + off, sizeof(nhdr));
        off += sizeof(Elf64_Nhdr);
        const size_t name_aligned = (static_cast<size_t>(nhdr.n_namesz) + 3U) & ~size_t{3U};
        const size_t desc_aligned = (static_cast<size_t>(nhdr.n_descsz) + 3U) & ~size_t{3U};
        if (name_aligned > len - off || desc_aligned > len - off - name_aligned) break;
        if (nhdr.n_type == NT_GNU_BUILD_ID && nhdr.n_namesz == 4 &&
            std::memcmp(buf + off, "GNU\0", 4) == 0 && nhdr.n_descsz > 0) {
            out_hex.clear();
            out_hex.reserve(static_cast<size_t>(nhdr.n_descsz) * 2U);
            const uint8_t* desc = buf + off + name_aligned;
            for (uint32_t i = 0; i < nhdr.n_descsz; ++i) {
                out_hex.push_back(kHex[(desc[i] >> 4) & 0xFU]);
                out_hex.push_back(kHex[desc[i] & 0xFU]);
            }
            return true;
        }
        off += name_aligned + desc_aligned;
    }
    return false;
}

} // namespace

bool readGnuBuildIdFromMemory(std::span<const uint8_t> bytes, std::string& out_hex) {
    out_hex.clear();
    if (bytes.size() < sizeof(Elf64_Ehdr)) return false;
    Elf64_Ehdr ehdr{};
    std::memcpy(&ehdr, bytes.data(), sizeof(ehdr));
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB) {
        return false;
    }
    if (ehdr.e_phoff > 0 && ehdr.e_phentsize >= sizeof(Elf64_Phdr)) {
        for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
            const uint64_t off = ehdr.e_phoff + static_cast<uint64_t>(i) * ehdr.e_phentsize;
            if (off + sizeof(Elf64_Phdr) > bytes.size()) break;
            Elf64_Phdr phdr{};
            std::memcpy(&phdr, bytes.data() + off, sizeof(phdr));
            if (phdr.p_type == PT_NOTE && phdr.p_filesz > 0 &&
                phdr.p_offset <= bytes.size() && phdr.p_filesz <= bytes.size() - phdr.p_offset) {
                if (scanNoteBufferForBuildId(bytes.data() + phdr.p_offset,
                                             static_cast<size_t>(phdr.p_filesz), out_hex)) {
                    return true;
                }
            }
        }
    }
    if (ehdr.e_shoff > 0 && ehdr.e_shentsize >= sizeof(Elf64_Shdr)) {
        for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
            const uint64_t off = ehdr.e_shoff + static_cast<uint64_t>(i) * ehdr.e_shentsize;
            if (off + sizeof(Elf64_Shdr) > bytes.size()) break;
            Elf64_Shdr shdr{};
            std::memcpy(&shdr, bytes.data() + off, sizeof(shdr));
            if (shdr.sh_type == SHT_NOTE && shdr.sh_size > 0 &&
                shdr.sh_offset <= bytes.size() && shdr.sh_size <= bytes.size() - shdr.sh_offset) {
                if (scanNoteBufferForBuildId(bytes.data() + shdr.sh_offset,
                                             static_cast<size_t>(shdr.sh_size), out_hex)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool readGnuBuildIdFromFile(const std::string& path, std::string& out_hex) {
    out_hex.clear();
    if (path.empty()) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    Elf64_Ehdr ehdr{};
    if (!f.read(reinterpret_cast<char*>(&ehdr), sizeof(ehdr))) return false;
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB) {
        return false;
    }
    if (ehdr.e_phoff > 0 && ehdr.e_phentsize >= sizeof(Elf64_Phdr)) {
        for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
            Elf64_Phdr phdr{};
            f.seekg(static_cast<std::streamoff>(ehdr.e_phoff + static_cast<uint64_t>(i) * ehdr.e_phentsize));
            if (!f.read(reinterpret_cast<char*>(&phdr), sizeof(phdr))) break;
            if (phdr.p_type != PT_NOTE || phdr.p_filesz < sizeof(Elf64_Nhdr) || phdr.p_filesz > (1U << 20)) {
                continue;
            }
            std::vector<uint8_t> note(static_cast<size_t>(phdr.p_filesz));
            f.seekg(static_cast<std::streamoff>(phdr.p_offset));
            if (f.read(reinterpret_cast<char*>(note.data()), static_cast<std::streamsize>(note.size())) &&
                scanNoteBufferForBuildId(note.data(), note.size(), out_hex)) {
                return true;
            }
        }
    }
    if (ehdr.e_shoff > 0 && ehdr.e_shentsize >= sizeof(Elf64_Shdr)) {
        for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
            Elf64_Shdr shdr{};
            f.seekg(static_cast<std::streamoff>(ehdr.e_shoff + static_cast<uint64_t>(i) * ehdr.e_shentsize));
            if (!f.read(reinterpret_cast<char*>(&shdr), sizeof(shdr))) break;
            if (shdr.sh_type != SHT_NOTE || shdr.sh_size < sizeof(Elf64_Nhdr) || shdr.sh_size > (1U << 20)) {
                continue;
            }
            std::vector<uint8_t> note(static_cast<size_t>(shdr.sh_size));
            f.seekg(static_cast<std::streamoff>(shdr.sh_offset));
            if (f.read(reinterpret_cast<char*>(note.data()), static_cast<std::streamsize>(note.size())) &&
                scanNoteBufferForBuildId(note.data(), note.size(), out_hex)) {
                return true;
            }
        }
    }
    return false;
}


bool findElf64SectionByNameNoAlloc(const uint8_t* base, size_t file_size,
                                   const char* section_name,
                                   Elf64SectionSpan& out,
                                   uint16_t* out_e_type) {
    out = {};
    if (!base || !section_name || file_size < sizeof(Elf64_Ehdr)) return false;
    Elf64_Ehdr ehdr{};
    std::memcpy(&ehdr, base, sizeof(ehdr));
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_shoff == 0 || ehdr.e_shnum == 0 ||
        ehdr.e_shentsize < sizeof(Elf64_Shdr) ||
        ehdr.e_shstrndx >= ehdr.e_shnum) {
        return false;
    }
    const uint64_t sh_table_bytes = static_cast<uint64_t>(ehdr.e_shnum) * ehdr.e_shentsize;
    if (ehdr.e_shoff > file_size || sh_table_bytes > file_size - ehdr.e_shoff) {
        return false;
    }
    if (out_e_type) *out_e_type = ehdr.e_type;

    Elf64_Shdr shstr_hdr{};
    std::memcpy(&shstr_hdr, base + ehdr.e_shoff + static_cast<uint64_t>(ehdr.e_shstrndx) * ehdr.e_shentsize, sizeof(shstr_hdr));
    if (shstr_hdr.sh_offset >= file_size || shstr_hdr.sh_size > file_size - shstr_hdr.sh_offset) {
        return false;
    }
    const char* shstr = reinterpret_cast<const char*>(base + shstr_hdr.sh_offset);
    const size_t shstr_len = static_cast<size_t>(shstr_hdr.sh_size);

    for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
        Elf64_Shdr sh{};
        std::memcpy(&sh, base + ehdr.e_shoff + static_cast<uint64_t>(i) * ehdr.e_shentsize, sizeof(sh));
        if (sh.sh_name >= shstr_len) continue;
        if (sh.sh_offset > file_size || sh.sh_size > file_size - sh.sh_offset) continue;
        const size_t max_name = shstr_len - sh.sh_name;
        const char* name = shstr + sh.sh_name;
        if (std::strncmp(name, section_name, max_name) == 0 &&
            std::strlen(section_name) < max_name &&
            name[std::strlen(section_name)] == '\0') {
            out.data = base + sh.sh_offset;
            out.size = static_cast<size_t>(sh.sh_size);
            out.offset = sh.sh_offset;
            return true;
        }
    }
    return false;
}

bool copyElf64PtLoadSegmentsNoAlloc(const uint8_t* elf_base, size_t elf_size,
                                    uint8_t* dst_base, size_t dst_size) {
    if (!elf_base || !dst_base || elf_size < sizeof(Elf64_Ehdr)) return false;
    Elf64_Ehdr ehdr{};
    std::memcpy(&ehdr, elf_base, sizeof(ehdr));
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_phoff == 0 || ehdr.e_phentsize < sizeof(Elf64_Phdr)) {
        return false;
    }
    const uint64_t ph_bytes = static_cast<uint64_t>(ehdr.e_phnum) * ehdr.e_phentsize;
    if (ehdr.e_phoff > elf_size || ph_bytes > elf_size - ehdr.e_phoff) {
        return false;
    }
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        Elf64_Phdr ph{};
        std::memcpy(&ph, elf_base + ehdr.e_phoff + static_cast<uint64_t>(i) * ehdr.e_phentsize, sizeof(ph));
        if (ph.p_type == PT_LOAD &&
            ph.p_offset <= elf_size && ph.p_filesz <= elf_size - ph.p_offset &&
            ph.p_vaddr <= dst_size && ph.p_filesz <= dst_size - ph.p_vaddr) {
            std::memcpy(dst_base + ph.p_vaddr, elf_base + ph.p_offset, static_cast<size_t>(ph.p_filesz));
        }
    }
    return true;
}


namespace {

uint16_t readU16Safe(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
uint32_t readU32Safe(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
uint64_t readU64Safe(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
int64_t readS64Safe(const uint8_t* p) {
    int64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
bool spanInBounds(size_t total, uint64_t off, uint64_t sz) {
    return off <= total && sz <= total - off;
}
std::string readCStringBounded(std::span<const uint8_t> bytes, uint64_t sec_off, uint64_t sec_sz, uint32_t str_off) {
    if (!spanInBounds(bytes.size(), sec_off, sec_sz) || str_off >= sec_sz) return {};
    const char* base = reinterpret_cast<const char*>(bytes.data() + sec_off + str_off);
    const size_t max_len = static_cast<size_t>(sec_sz - str_off);
    const void* nul = std::memchr(base, '\0', max_len);
    return nul ? std::string(base, static_cast<const char*>(nul) - base) : std::string(base, max_len);
}

} // namespace

bool parseElf64Headers(std::span<const uint8_t> bytes,
                       uint16_t* out_e_type,
                       uint16_t* out_e_machine,
                       std::vector<Elf64SegmentInfo>* out_segments,
                       std::vector<Elf64FullSectionInfo>* out_sections,
                       std::string& err) {
    if (bytes.size() < kElf64EhdrSize ||
        bytes[0] != 0x7F || bytes[1] != 'E' || bytes[2] != 'L' || bytes[3] != 'F' ||
        bytes[4] != 2 /* ELFCLASS64 */ || bytes[5] != 1 /* ELFDATA2LSB */) {
        err = "Invalid ELF64 little-endian header";
        return false;
    }
    if (out_e_type) *out_e_type = readU16Safe(bytes.data() + 16);
    if (out_e_machine) *out_e_machine = readU16Safe(bytes.data() + 18);

    if (out_segments) {
        out_segments->clear();
        const uint64_t e_phoff = readU64Safe(bytes.data() + 32);
        const uint16_t e_phentsize = readU16Safe(bytes.data() + 54);
        const uint16_t e_phnum = readU16Safe(bytes.data() + 56);
        if (e_phnum > 0 && e_phentsize >= 56 &&
            spanInBounds(bytes.size(), e_phoff, static_cast<uint64_t>(e_phnum) * e_phentsize)) {
            out_segments->reserve(e_phnum);
            for (uint16_t i = 0; i < e_phnum; ++i) {
                const uint8_t* p = bytes.data() + e_phoff + static_cast<size_t>(i) * e_phentsize;
                Elf64SegmentInfo seg;
                seg.type = readU32Safe(p + 0);
                seg.flags = readU32Safe(p + 4);
                seg.offset = readU64Safe(p + 8);
                seg.vaddr = readU64Safe(p + 16);
                seg.filesz = readU64Safe(p + 32);
                seg.memsz = readU64Safe(p + 40);
                out_segments->push_back(seg);
            }
        }
    }

    if (out_sections) {
        out_sections->clear();
        const uint64_t e_shoff = readU64Safe(bytes.data() + 40);
        const uint16_t e_shentsize = readU16Safe(bytes.data() + 58);
        const uint16_t e_shnum = readU16Safe(bytes.data() + 60);
        const uint16_t e_shstrndx = readU16Safe(bytes.data() + 62);
        if (e_shnum == 0) return true;
        if (e_shstrndx >= e_shnum || e_shentsize < 64 ||
            !spanInBounds(bytes.size(), e_shoff, static_cast<uint64_t>(e_shnum) * e_shentsize)) {
            err = "Corrupt ELF64 section header table";
            return false;
        }
        const uint8_t* shstr_p = bytes.data() + e_shoff + static_cast<size_t>(e_shstrndx) * e_shentsize;
        const uint64_t shstr_off = readU64Safe(shstr_p + 24);
        const uint64_t shstr_sz = readU64Safe(shstr_p + 32);
        if (!spanInBounds(bytes.size(), shstr_off, shstr_sz)) {
            err = "Out-of-bounds .shstrtab";
            return false;
        }
        out_sections->reserve(e_shnum);
        for (uint16_t i = 0; i < e_shnum; ++i) {
            const uint8_t* p = bytes.data() + e_shoff + static_cast<size_t>(i) * e_shentsize;
            Elf64FullSectionInfo sec;
            const uint32_t sh_name = readU32Safe(p + 0);
            sec.name = readCStringBounded(bytes, shstr_off, shstr_sz, sh_name);
            sec.type = readU32Safe(p + 4);
            sec.flags = readU64Safe(p + 8);
            sec.addr = readU64Safe(p + 16);
            sec.offset = readU64Safe(p + 24);
            sec.size = readU64Safe(p + 32);
            sec.link = readU32Safe(p + 40);
            sec.info = readU32Safe(p + 44);
            sec.addralign = readU64Safe(p + 48);
            sec.entsize = readU64Safe(p + 56);
            out_sections->push_back(std::move(sec));
        }
    }
    return true;
}

int Elf64RelocatableImage::findSectionIndex(std::string_view name) const {
    for (size_t i = 0; i < sections.size(); ++i) {
        if (sections[i].name == name) return static_cast<int>(i);
    }
    return -1;
}

bool Elf64RelocatableImage::loadFromFile(const std::string& path, Elf64RelocatableImage& out, std::string& err) {
    out = Elf64RelocatableImage{};
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        err = "Cannot open ELF64 file: " + path;
        return false;
    }
    out.raw.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    uint16_t e_type = 0;
    uint16_t e_machine = 0;
    if (!parseElf64Headers(out.raw, &e_type, &e_machine, nullptr, &out.sections, err)) {
        err += " in: " + path;
        return false;
    }
    if (e_type != 1 /* ET_REL */ || e_machine != 183 /* EM_AARCH64 */) {
        err = "Invalid ELF64 AArch64 ET_REL header in: " + path;
        return false;
    }

    int sym_idx = out.findSectionIndex(".symtab");
    if (sym_idx >= 0) {
        const auto& sym_sh = out.sections[static_cast<size_t>(sym_idx)];
        if (!spanInBounds(out.raw.size(), sym_sh.offset, sym_sh.size) ||
            sym_sh.link >= out.sections.size() ||
            !spanInBounds(out.raw.size(), out.sections[sym_sh.link].offset, out.sections[sym_sh.link].size)) {
            err = "Out-of-bounds .symtab/.strtab in: " + path;
            return false;
        }
        const auto& str_sh = out.sections[sym_sh.link];
        for (uint64_t off = sym_sh.offset;
             sym_sh.entsize >= 24 && off + sym_sh.entsize <= sym_sh.offset + sym_sh.size;
             off += sym_sh.entsize) {
            const uint8_t* p = out.raw.data() + off;
            Elf64RelocSymbol sym;
            sym.name = readCStringBounded(out.raw, str_sh.offset, str_sh.size, readU32Safe(p + 0));
            sym.info = p[4];
            sym.shndx = readU16Safe(p + 6);
            sym.value = readU64Safe(p + 8);
            sym.size = readU64Safe(p + 16);
            out.symbols.push_back(std::move(sym));
        }
    }

    for (const auto& sec : out.sections) {
        if (sec.type != 4U /* SHT_RELA */ || sec.entsize < 24) continue;
        if (!spanInBounds(out.raw.size(), sec.offset, sec.size)) continue;
        for (uint64_t off = sec.offset; off + sec.entsize <= sec.offset + sec.size; off += sec.entsize) {
            const uint8_t* p = out.raw.data() + off;
            const uint64_t r_info = readU64Safe(p + 8);
            Elf64RelaEntry rela;
            rela.target_section = sec.info;
            rela.offset = readU64Safe(p + 0);
            rela.sym_index = static_cast<uint32_t>(r_info >> 32);
            rela.type = static_cast<uint32_t>(r_info & 0xFFFFFFFFULL);
            rela.addend = readS64Safe(p + 16);
            out.relas.push_back(rela);
        }
    }
    return true;
}

} // namespace mali_bionic::elf

