#include "mali_kbase_plugins/elf_ko_loader.hpp"

#include "lifted_kbase_cpu.h"
#include "elf64_image.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>

namespace mali_bionic {

namespace {


uint32_t readU32Le(const uint8_t *p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

int32_t readS32Le(const uint8_t *p) {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}



} // namespace

uint32_t ELF64KoLoaderPass::resolveProfileId(const std::string &mod_label) {
    if (mod_label.find("husky_r54p1") != std::string::npos) return KO_PROFILE_HUSKY_R54P1;
    if (mod_label.find("gs201_r47p0") != std::string::npos) return KO_PROFILE_GS201_R47P0;
    if (mod_label.find("gs101_r47p0") != std::string::npos) return KO_PROFILE_GS101_R47P0_JM;
    return KO_PROFILE_R44P1;
}

bool ELF64KoLoaderPass::parse(const std::string &mod_label, const std::string &ko_path, std::string &err) {
    mali_bionic::elf::Elf64RelocatableImage img;
    if (!mali_bionic::elf::Elf64RelocatableImage::loadFromFile(ko_path, img, err)) {
        return false;
    }

    *this = ELF64KoLoaderPass{};
    label = mod_label;
    path = ko_path;
    profile_id = resolveProfileId(mod_label);

    const int sym_sidx = img.findSectionIndex(".symtab");
    const int text_sidx = img.findSectionIndex(".text");
    const int ro_sidx = img.findSectionIndex(".rodata");
    if (sym_sidx < 0 || text_sidx < 0 || ro_sidx < 0) {
        err = "Missing .symtab, .text, or .rodata in " + ko_path;
        return false;
    }
    text_idx = static_cast<uint16_t>(text_sidx);
    ro_idx = static_cast<uint16_t>(ro_sidx);

    const auto &text_sh = img.sections[static_cast<size_t>(text_sidx)];
    const auto &ro_sh = img.sections[static_cast<size_t>(ro_sidx)];
    if (text_sh.offset + text_sh.size > img.raw.size() || ro_sh.offset + ro_sh.size > img.raw.size()) {
        err = "Out-of-bounds .text/.rodata in: " + ko_path;
        return false;
    }
    text.assign(img.raw.begin() + static_cast<std::ptrdiff_t>(text_sh.offset),
                img.raw.begin() + static_cast<std::ptrdiff_t>(text_sh.offset + text_sh.size));
    rodata.assign(img.raw.begin() + static_cast<std::ptrdiff_t>(ro_sh.offset),
                  img.raw.begin() + static_cast<std::ptrdiff_t>(ro_sh.offset + ro_sh.size));

    std::set<uint64_t> ro_bounds = {0ULL, static_cast<uint64_t>(rodata.size())};
    const auto &syms = img.symbols;
    for (const auto &sym : syms) {
        if (sym.shndx == ro_idx) {
            if (sym.value <= rodata.size()) ro_bounds.insert(sym.value);
            if (sym.size > 0 && sym.value + sym.size <= rodata.size()) ro_bounds.insert(sym.value + sym.size);
            if (!sym.name.empty() && sym.name[0] != '$') ro_sym_by_addr[sym.value] = sym.name;
        }
        if (!sym.name.empty()) {
            sym_by_name[sym.name] = {sym.info, sym.shndx, sym.value, sym.size};
            if (sym.shndx == text_idx && sym.name[0] != '$' &&
                (sym.name.size() < 7 || sym.name.substr(sym.name.size() - 7) != ".cfi_jt")) {
                sym_by_addr[sym.value] = sym.name;
            }
        }
    }

    for (const auto &r : img.relas) {
        if (r.target_section == static_cast<uint32_t>(text_idx) && r.sym_index < syms.size()) {
            const uint64_t r_offset = r.offset;
            const uint32_t r_type = r.type;
            const uint32_t r_sym = r.sym_index;
            const int64_t r_addend = r.addend;
            if (true) {
                {
                    relas[r_offset] = {
                        r_type,
                        syms[r_sym].name,
                        syms[r_sym].shndx,
                        syms[r_sym].value,
                        r_addend
                    };
                    if (syms[r_sym].shndx == ro_idx) {
                        const int64_t target_ro = static_cast<int64_t>(syms[r_sym].value) + r_addend;
                        if (target_ro >= 0 && static_cast<uint64_t>(target_ro) <= rodata.size()) {
                            ro_bounds.insert(static_cast<uint64_t>(target_ro));
                        }
                    }
                }
            }
        }
    }

    ro_boundaries.assign(ro_bounds.begin(), ro_bounds.end());
    return true;
}

uint32_t ELF64KoLoaderPass::inferRodataSliceSize(uint64_t off_ro) const {
    if (off_ro >= rodata.size()) return 4U;
    auto it = std::upper_bound(ro_boundaries.begin(), ro_boundaries.end(), off_ro);
    uint64_t next_b = (it != ro_boundaries.end()) ? *it : rodata.size();
    if (next_b > rodata.size()) next_b = rodata.size();
    const uint32_t sz = (next_b > off_ro) ? static_cast<uint32_t>(next_b - off_ro) : 4U;
    const uint32_t rem = static_cast<uint32_t>(rodata.size() - off_ro);
    return std::max<uint32_t>(1U, std::min<uint32_t>(sz, rem));
}

void ELF64KoLoaderPass::discoverRodataTables(const std::vector<std::string> &target_functions) {
    ro_tables.clear();
    const auto &dec = AArch64MCDecoder::instance();

    for (const std::string &fn : target_functions) {
        auto it = sym_by_name.find(fn);
        if (it == sym_by_name.end()) continue;
        const uint64_t start = it->second.st_value;
        const uint64_t end = start + it->second.st_size;
        for (uint64_t pc = start; pc + 4 <= end && pc + 4 <= text.size(); pc += 4) {
            const auto d = dec.decode(pc, readInsn(pc));
            if (d.valid && d.kind == AArch64OpcodeKind::Adrp) {
                const KoRelaEntry *rel = relocAt(pc);
                if (rel && rel->sym_shndx == ro_idx) {
                    const int64_t raw_off = static_cast<int64_t>(rel->sym_val) + rel->r_addend;
                    if (raw_off < 0 || static_cast<uint64_t>(raw_off) >= rodata.size()) continue;
                    const uint64_t off_ro = static_cast<uint64_t>(raw_off);
                    if (ro_tables.count(off_ro)) continue;
                    KoRodataTableDesc desc;
                    desc.offset = static_cast<uint32_t>(off_ro);
                    desc.size = inferRodataSliceSize(off_ro);
                    desc.fallback_symbol = "g_lifted_" + label + "_rodata_" + std::to_string(off_ro);
                    ro_tables[off_ro] = std::move(desc);
                }
            }
        }
    }
}

const KoRelaEntry *ELF64KoLoaderPass::relocAt(uint64_t pc) const {
    auto it = relas.find(pc);
    return (it != relas.end()) ? &it->second : nullptr;
}

std::string ELF64KoLoaderPass::resolveCallTargetName(uint64_t pc, const DecodedAArch64Insn &inst) const {
    if (const KoRelaEntry *rel = relocAt(pc)) {
        if (!rel->sym_name.empty()) {
            return rel->sym_name;
        }
        const uint64_t taddr = static_cast<uint64_t>(static_cast<int64_t>(rel->sym_val) + rel->r_addend);
        auto it = sym_by_addr.find(taddr);
        if (it != sym_by_addr.end()) return it->second;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "sub_%llx", static_cast<unsigned long long>(taddr));
        return buf;
    }

    const uint64_t taddr = inst.has_branch_target ? inst.branch_target : pc;
    auto it = sym_by_addr.find(taddr);
    if (it != sym_by_addr.end()) return it->second;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "sub_%llx", static_cast<unsigned long long>(taddr));
    return buf;
}

uint32_t ELF64KoLoaderPass::readInsn(uint64_t pc) const {
    if (pc + 4 > text.size()) return 0xD503201FU; // NOP
    return readU32Le(&text[pc]);
}

uint64_t ELF64KoLoaderPass::getFuncExtent(uint64_t faddr) const {
    auto it = sym_by_addr.find(faddr);
    if (it != sym_by_addr.end()) {
        auto sit = sym_by_name.find(it->second);
        if (sit != sym_by_name.end() && sit->second.st_size > 0) {
            return sit->second.st_size;
        }
    }
    return 4ULL;
}

uint64_t ELF64KoLoaderPass::findFuncStart(uint64_t addr) const {
    auto it = sym_by_addr.upper_bound(addr);
    if (it == sym_by_addr.begin()) return 0ULL;
    --it;
    return it->first;
}

std::string ELF64KoLoaderPass::getFuncName(uint64_t faddr) const {
    auto it = sym_by_addr.find(faddr);
    return (it != sym_by_addr.end()) ? it->second : "";
}

std::vector<uint64_t> ELF64KoLoaderPass::detectJumpTable(
    uint64_t faddr, uint64_t end_addr, uint64_t pc,
    const std::vector<uint64_t> &sorted_leaders,
    const std::map<uint64_t, std::vector<uint64_t>> &preds) const {
    (void)sorted_leaders;
    (void)preds;

    const auto &dec = AArch64MCDecoder::instance();

    // Collect candidate .rodata tables referenced by ADRP in this function whose
    // inferred boundary size is a 4-byte-aligned table in [8, 512] bytes.
    std::vector<std::pair<uint64_t, const KoRodataTableDesc *>> fn_jtabs;
    for (uint64_t cur = faddr; cur + 4 <= end_addr && cur + 4 <= text.size(); cur += 4) {
        const auto d = dec.decode(cur, readInsn(cur));
        if (d.valid && d.kind == AArch64OpcodeKind::Adrp) {
            const KoRelaEntry *rel = relocAt(cur);
            if (rel && rel->sym_shndx == ro_idx) {
                const uint64_t off_ro = static_cast<uint64_t>(
                    static_cast<int64_t>(rel->sym_val) + rel->r_addend);
                auto jt_it = ro_tables.find(off_ro);
                if (jt_it != ro_tables.end() &&
                    jt_it->second.size >= 8U &&
                    jt_it->second.size <= 512U) {
                    fn_jtabs.emplace_back(cur, &jt_it->second);
                }
            }
        }
    }

    // Locate the preceding ADR instruction feeding the relative branch base.
    uint64_t adr_pc = (pc >= 12) ? (pc - 12) : faddr;
    for (uint64_t back = 1; back <= 6 && pc >= faddr + back * 4; ++back) {
        const uint64_t probe_pc = pc - back * 4;
        const auto d = dec.decode(probe_pc, readInsn(probe_pc));
        if (d.valid && d.kind == AArch64OpcodeKind::Adr) {
            adr_pc = d.adrTargetRva();
            break;
        }
    }

    auto is_valid_fn_pc = [&](uint64_t target) -> bool {
        return target >= faddr && target < end_addr && ((target - faddr) % 4U == 0U);
    };

    auto table_matches_adr = [&](const KoRodataTableDesc *jt) -> bool {
        if (!jt || jt->offset + 4U > rodata.size()) return false;
        const int32_t rel0 = readS32Le(&rodata[jt->offset]);
        const uint64_t t0 = static_cast<uint64_t>(static_cast<int64_t>(adr_pc) + rel0) & 0xFFFFFFFFULL;
        return is_valid_fn_pc(t0);
    };

    const KoRodataTableDesc *matched_jt = nullptr;
    for (auto it = fn_jtabs.rbegin(); it != fn_jtabs.rend(); ++it) {
        if (it->first < pc && table_matches_adr(it->second)) {
            matched_jt = it->second;
            break;
        }
    }
    if (!matched_jt) {
        for (const auto &jt_pair : fn_jtabs) {
            if (table_matches_adr(jt_pair.second)) {
                matched_jt = jt_pair.second;
                break;
            }
        }
    }

    std::vector<uint64_t> targets;
    if (matched_jt && matched_jt->offset + matched_jt->size <= rodata.size()) {
        const uint32_t n_entries = matched_jt->size / 4U;
        for (uint32_t e = 0; e < n_entries; ++e) {
            const int32_t rel32 = readS32Le(&rodata[matched_jt->offset + e * 4U]);
            const uint64_t t_pc = static_cast<uint64_t>(static_cast<int64_t>(adr_pc) + rel32) & 0xFFFFFFFFULL;
            if (is_valid_fn_pc(t_pc)) {
                targets.push_back(t_pc);
            }
        }
    }
    return targets;
}

} // namespace mali_bionic
