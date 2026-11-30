#include "lifting/elf_callgraph.h"

#include "lifting/aarch64_mc_decoder.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <elf.h>
#include <fstream>
#include <set>
#include <string>

#include <llvm/DebugInfo/DWARF/DWARFContext.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/MemoryBuffer.h>

namespace mali_bionic {

bool ELF64LoaderAndCallGraphPass::loadAndPrepareOnly(const std::string &so_path, uint64_t img_base, bool seed_all) {
        image_base = img_base;
        seed_all_dynsyms = seed_all;
        std::ifstream in(so_path, std::ios::binary);
        if (!in) return false;
        raw.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.size() < 64 || raw[0] != 0x7f || raw[1] != 'E' || raw[2] != 'L' || raw[3] != 'F' || raw[4] != 2) {
            return false;
        }
        uint16_t machine = *reinterpret_cast<const uint16_t *>(&raw[18]);
        if (machine != 183) return false;

        for (size_t i = 0; i + 16 < raw.size(); ++i) {
            if (raw[i] == 'r' && raw[i + 1] >= '0' && raw[i + 1] <= '9') {
                size_t j = i + 1;
                while (j < i + 20 && ((raw[j] >= '0' && raw[j] <= '9') || (raw[j] >= 'a' && raw[j] <= 'z') || raw[j] == '-')) j++;
                std::string cand(reinterpret_cast<const char *>(&raw[i]), j - i);
                if (cand.find('p') != std::string::npos && cand.find("-0") != std::string::npos && cand.size() >= 10) {
                    driver_version = cand;
                    break;
                }
            }
        }

        uint64_t e_phoff = readU64(raw, 32);
        uint16_t e_phentsize = *reinterpret_cast<const uint16_t *>(&raw[54]);
        uint16_t e_phnum = *reinterpret_cast<const uint16_t *>(&raw[56]);
        uint64_t max_vaddr = 0;
        struct PtLoad { uint64_t vaddr, offset, filesz, memsz; uint32_t flags; };
        std::vector<PtLoad> loads;
        for (uint16_t i = 0; i < e_phnum; ++i) {
            uint64_t off = e_phoff + i * e_phentsize;
            uint32_t p_type = readU32(raw, off);
            uint32_t p_flags = readU32(raw, off + 4);
            uint64_t p_offset = readU64(raw, off + 8);
            uint64_t p_vaddr = readU64(raw, off + 16);
            uint64_t p_filesz = readU64(raw, off + 32);
            uint64_t p_memsz = readU64(raw, off + 40);
            if (p_type == 1) {
                loads.push_back({p_vaddr, p_offset, p_filesz, p_memsz, p_flags});
                if (p_vaddr + p_memsz > max_vaddr) max_vaddr = p_vaddr + p_memsz;
            }
        }
        uint64_t img_sz = (max_vaddr + 0xFFFFULL) & ~0xFFFFULL;
        elf.assign(img_sz, 0);
        for (const auto &ld : loads) {
            if (ld.filesz > 0 && ld.offset + ld.filesz <= raw.size()) {
                std::memcpy(&elf[ld.vaddr], &raw[ld.offset], ld.filesz);
            }
            if (ld.flags & 1) text_ranges.push_back({ld.vaddr, ld.vaddr + ld.filesz});
        }

        uint64_t e_shoff = readU64(raw, 40);
        uint16_t e_shentsize = *reinterpret_cast<const uint16_t *>(&raw[58]);
        uint16_t e_shnum = *reinterpret_cast<const uint16_t *>(&raw[60]);
        uint16_t e_shstrndx = *reinterpret_cast<const uint16_t *>(&raw[62]);
        uint64_t shstr_off = readU64(raw, e_shoff + e_shstrndx * e_shentsize + 24);
        for (uint16_t i = 0; i < e_shnum; ++i) {
            uint64_t off = e_shoff + i * e_shentsize;
            uint32_t sh_name = readU32(raw, off);
            uint64_t sh_addr = readU64(raw, off + 16);
            uint64_t sh_offset = readU64(raw, off + 24);
            uint64_t sh_size = readU64(raw, off + 32);
            uint64_t sh_entsize = readU64(raw, off + 56);
            const char *sname = reinterpret_cast<const char *>(&raw[shstr_off + sh_name]);
            sections[sname] = {sh_addr, sh_offset, sh_size, sh_entsize};
        }

        if (sections.count(".note.gnu.build-id")) {
            auto sec = sections[".note.gnu.build-id"];
            if (sec.offset + 22 <= raw.size()) {
                char hexbuf[16];
                std::snprintf(hexbuf, sizeof(hexbuf), "%02x%02x%02x",
                              raw[sec.offset + 16], raw[sec.offset + 17], raw[sec.offset + 18]);
                build_id_short = hexbuf;
            }
        }

        parseEhFrame();
        parseDynsym();
        applyRelocations();
        parsePlt();
        closure_plts = plt_map;
        for (const auto &kv : func_by_addr) sorted_fstarts.push_back(kv.first);

        discoverVulkanAndKbaseEntries();
        detectCtxMallocOffset();
        loadDwarfDebugLines();
        return true;
    }

bool ELF64LoaderAndCallGraphPass::run(const std::string &so_path, uint64_t img_base, bool seed_all) {
        if (!loadAndPrepareOnly(so_path, img_base, seed_all)) return false;
        computeClosure();
        return true;
    }

bool ELF64LoaderAndCallGraphPass::isExecAddr(uint64_t addr) const {
        for (const auto &r : text_ranges) {
            if (addr >= r.first && addr < r.second) return true;
        }
        return false;
    }

void ELF64LoaderAndCallGraphPass::parseEhFrame() {
        if (!sections.count(".eh_frame")) return;
        auto sec = sections[".eh_frame"];
        uint64_t pos = sec.offset;
        uint64_t end = sec.offset + sec.size;
        while (pos + 4 <= end) {
            uint32_t len = readU32(raw, pos);
            if (len == 0 || len == 0xFFFFFFFFU) break;
            uint64_t entry_start = pos + 4;
            uint64_t entry_end = entry_start + len;
            if (entry_end > end) break;
            uint32_t cie_id = readU32(raw, entry_start);
            if (cie_id != 0 && entry_start + 12 <= entry_end) {
                int32_t pc_rel = readS32(raw, entry_start + 4);
                uint32_t fn_len = readU32(raw, entry_start + 8);
                uint64_t fn_start = static_cast<uint64_t>(static_cast<int64_t>(sec.addr + (entry_start + 4 - sec.offset)) + pc_rel);
                if (isExecAddr(fn_start) && fn_len > 0 && fn_len < 0x200000) {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "sub_%08" PRIx64, fn_start);
                    func_by_addr[fn_start] = {buf, fn_len};
                }
            }
            pos = entry_end;
        }
    }

void ELF64LoaderAndCallGraphPass::parseDynsym() {
        if (!sections.count(".dynsym") || !sections.count(".dynstr")) return;
        auto dsym = sections[".dynsym"];
        auto dstr = sections[".dynstr"];
        size_t count = dsym.size / 24;
        dynsyms.resize(count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t off = dsym.offset + i * 24;
            uint32_t st_name = readU32(raw, off);
            uint8_t st_info = raw[off + 4];
            uint16_t st_shndx = *reinterpret_cast<const uint16_t *>(&raw[off + 6]);
            uint64_t st_value = readU64(raw, off + 8);
            uint64_t st_size = readU64(raw, off + 16);
            std::string name(reinterpret_cast<const char *>(&raw[dstr.offset + st_name]));
            dynsyms[i] = {name, st_value, st_size, st_shndx};
            if (name == "HMI" && st_value != 0) {
                hmi_rva = st_value;
            }
            if (st_value != 0 && (st_info & 0xF) == 2) {
                uint64_t sz = st_size;
                if (sz == 0 && func_by_addr.count(st_value)) sz = func_by_addr[st_value].second;
                func_by_addr[st_value] = {name, sz};
                addr_by_name[name] = st_value;
                if (st_shndx != 0) exported_funcs.push_back({name, st_value});
            } else if (st_value != 0 && st_shndx != 0 && !name.empty()) {
                exported_data.push_back({name, st_value});
            }
        }
    }

void ELF64LoaderAndCallGraphPass::applyRelocations() {
        if (sections.count(".relr.dyn")) {
            auto rsec = sections[".relr.dyn"];
            uint64_t where = 0;
            for (uint64_t pos = rsec.offset; pos + 8 <= rsec.offset + rsec.size; pos += 8) {
                uint64_t entry = readU64(raw, pos);
                if ((entry & 1ULL) == 0) {
                    where = entry;
                    if (where + 8 <= elf.size()) {
                        uint64_t val = readU64(elf, where) & 0xFFFFFFFFFFFFULL;
                        writeU64(elf, where, val);
                        relocated_data_slots.insert(where);
                    }
                    where += 8;
                } else {
                    uint64_t bitmap = entry >> 1;
                    for (unsigned b = 0; b < 63; ++b) {
                        if ((bitmap >> b) & 1ULL) {
                            uint64_t slot = where + b * 8ULL;
                            if (slot + 8 <= elf.size()) {
                                uint64_t val = readU64(elf, slot) & 0xFFFFFFFFFFFFULL;
                                writeU64(elf, slot, val);
                                relocated_data_slots.insert(slot);
                            }
                        }
                    }
                    where += 63ULL * 8ULL;
                }
            }
        }
        if (!sections.count(".rela.dyn")) return;
        auto sec = sections[".rela.dyn"];
        if (sec.size >= 4 && std::memcmp(&raw[sec.offset], "APS2", 4) == 0) {
            size_t pos = sec.offset + 4;
            int64_t num_relocs = readSLEB128(raw, pos);
            int64_t cur_offset = readSLEB128(raw, pos);
            int64_t cur_addend = 0;
            int64_t done = 0;
            while (done < num_relocs && pos < sec.offset + sec.size) {
                int64_t grp_size = readSLEB128(raw, pos);
                int64_t grp_flags = readSLEB128(raw, pos);
                int64_t grp_off_delta = (grp_flags & 2) ? readSLEB128(raw, pos) : 0;
                int64_t grp_info = (grp_flags & 1) ? readSLEB128(raw, pos) : 0;
                if ((grp_flags & 8) && (grp_flags & 4)) cur_addend += readSLEB128(raw, pos);
                else if (!(grp_flags & 8)) cur_addend = 0;
                for (int64_t g = 0; g < grp_size; ++g) {
                    cur_offset += (grp_flags & 2) ? grp_off_delta : readSLEB128(raw, pos);
                    uint64_t r_info = (grp_flags & 1) ? static_cast<uint64_t>(grp_info) : static_cast<uint64_t>(readSLEB128(raw, pos));
                    if ((grp_flags & 8) && !(grp_flags & 4)) cur_addend += readSLEB128(raw, pos);
                    uint32_t r_type = static_cast<uint32_t>(r_info & 0xFFFFFFFFULL);
                    uint32_t sym_idx = static_cast<uint32_t>(r_info >> 32);
                    if (static_cast<uint64_t>(cur_offset) + 8 <= elf.size()) {
                        if (r_type == 1027) {
                            writeU64(elf, cur_offset, static_cast<uint64_t>(cur_addend));
                            relocated_data_slots.insert(static_cast<uint64_t>(cur_offset));
                        } else if (sym_idx > 0 && sym_idx < dynsyms.size()) {
                            if (dynsyms[sym_idx].shndx != 0 && dynsyms[sym_idx].value != 0) {
                                writeU64(elf, cur_offset, dynsyms[sym_idx].value + cur_addend);
                                relocated_data_slots.insert(static_cast<uint64_t>(cur_offset));
                            } else if (dynsyms[sym_idx].shndx == 0 && (r_type == 1025 || r_type == 257)) {
                                glob_dat_relocs.push_back({static_cast<uint64_t>(cur_offset), r_type, dynsyms[sym_idx].name});
                            }
                        }
                    }
                    done++;
                }
            }
        } else {
            for (size_t pos = sec.offset; pos + 24 <= sec.offset + sec.size; pos += 24) {
                uint64_t r_offset = readU64(raw, pos);
                uint64_t r_info = readU64(raw, pos + 8);
                int64_t r_addend = static_cast<int64_t>(readU64(raw, pos + 16));
                uint32_t r_type = static_cast<uint32_t>(r_info & 0xFFFFFFFFULL);
                uint32_t sym_idx = static_cast<uint32_t>(r_info >> 32);
                if (r_offset + 8 <= elf.size()) {
                    if (r_type == 1027) {
                        writeU64(elf, r_offset, static_cast<uint64_t>(r_addend));
                        relocated_data_slots.insert(r_offset);
                    } else if (sym_idx > 0 && sym_idx < dynsyms.size()) {
                        if (dynsyms[sym_idx].shndx != 0 && dynsyms[sym_idx].value != 0) {
                            writeU64(elf, r_offset, dynsyms[sym_idx].value + r_addend);
                            relocated_data_slots.insert(r_offset);
                        } else if (dynsyms[sym_idx].shndx == 0 && (r_type == 1025 || r_type == 257)) {
                            glob_dat_relocs.push_back({r_offset, r_type, dynsyms[sym_idx].name});
                        }
                    }
                }
            }
        }
    }

void ELF64LoaderAndCallGraphPass::parsePlt() {
        if (!sections.count(".rela.plt") || !sections.count(".plt")) return;
        auto rplt = sections[".rela.plt"];
        std::map<uint64_t, std::string> got_plt;
        for (size_t i = 0; i < rplt.size / 24; ++i) {
            uint64_t r_offset = readU64(raw, rplt.offset + i * 24);
            uint64_t r_info = readU64(raw, rplt.offset + i * 24 + 8);
            uint32_t sym_idx = static_cast<uint32_t>(r_info >> 32);
            if (sym_idx < dynsyms.size()) got_plt[r_offset] = dynsyms[sym_idx].name;
        }
        auto plt = sections[".plt"];
        const auto &mc_dec = AArch64MCDecoder::instance();
        for (uint64_t pc = plt.addr; pc + 16 <= plt.addr + plt.size; pc += 4) {
            const auto d0 = mc_dec.decode(pc, readU32(elf, pc));
            const auto d1 = mc_dec.decode(pc + 4, readU32(elf, pc + 4));
            const auto d3 = mc_dec.decode(pc + 12, readU32(elf, pc + 12));
            if (d0.kind == AArch64OpcodeKind::Adrp && d0.operandRegIndex(0) == 16U &&
                d1.kind == AArch64OpcodeKind::LoadImmUnsigned && d1.mem_access_bytes == 8U &&
                d1.operandRegIndex(0) == 17U && d1.operandRegIndex(1) == 16U &&
                d3.kind == AArch64OpcodeKind::IndirectBranch && d3.operandRegIndex(0) == 17U) {
                const uint64_t g = d0.adrpTargetRva() + d1.memImmOffsetBytes();
                if (got_plt.count(g)) plt_map[pc] = got_plt[g];
            }
        }
    }

bool ELF64LoaderAndCallGraphPass::isExecutableRva(uint64_t addr) const {
        return isExecAddr(addr);
    }

uint64_t ELF64LoaderAndCallGraphPass::findFuncStart(uint64_t addr) const {
        if (func_by_addr.count(addr)) return addr;
        auto it = std::upper_bound(sorted_fstarts.begin(), sorted_fstarts.end(), addr);
        if (it != sorted_fstarts.begin()) {
            --it;
            uint64_t st = *it;
            uint64_t sz = func_by_addr.at(st).second;
            if (addr >= st && addr < st + sz) return st;
        }
        return 0;
    }

uint64_t ELF64LoaderAndCallGraphPass::getFuncExtent(uint64_t faddr) const {
        if (func_by_addr.count(faddr) && func_by_addr.at(faddr).second > 0) {
            return func_by_addr.at(faddr).second;
        }
        uint64_t fst = findFuncStart(faddr);
        if (fst != 0 && func_by_addr.count(fst)) {
            uint64_t sz = func_by_addr.at(fst).second;
            if (faddr >= fst && faddr < fst + sz) {
                return (fst + sz) - faddr;
            }
        }
        auto it = std::upper_bound(sorted_fstarts.begin(), sorted_fstarts.end(), faddr);
        if (it != sorted_fstarts.end() && *it > faddr) {
            return std::min<uint64_t>(*it - faddr, 0x1000ULL);
        }
        return 0x1000ULL;
    }

void ELF64LoaderAndCallGraphPass::discoverVulkanAndKbaseEntries() {
        // 1. Discover vk_hal_open from Android HAL Module Info (HMI->methods->open)
        if (hmi_rva != 0 && hmi_rva + 40 <= elf.size()) {
            uint64_t methods_ptr = readU64(elf, hmi_rva + 32) & 0xFFFFFFFFFFFFULL;
            if (methods_ptr != 0 && methods_ptr + 8 <= elf.size()) {
                uint64_t open_fn = readU64(elf, methods_ptr) & 0xFFFFFFFFFFFFULL;
                uint64_t fst = findFuncStart(open_fn);
                if (fst != 0) addr_by_name["vk_hal_open"] = fst;
            }
        }

        // 2. Discover full .data.rel.ro Vulkan ICD dispatch table & core Vulkan entry points
        if (sections.count(".rodata") && sections.count(".data.rel.ro")) {
            auto ro = sections[".rodata"];
            auto relro = sections[".data.rel.ro"];
            const char *anchor = "vkCreateInstance";
            size_t alen = std::strlen(anchor);
            uint64_t anchor_va = 0;
            for (uint64_t off = 0; off + alen + 1 <= ro.size; ++off) {
                if ((off == 0 || elf[ro.addr + off - 1] == 0) &&
                    std::memcmp(&elf[ro.addr + off], anchor, alen + 1) == 0) {
                    anchor_va = ro.addr + off;
                    break;
                }
            }
            if (anchor_va != 0) {
                for (uint64_t pos = relro.addr; pos + 64 <= relro.addr + relro.size; pos += 8) {
                    uint64_t val = readU64(elf, pos) & 0xFFFFFFFFFFFFULL;
                    if (val == anchor_va) {
                        for (uint64_t stride : {40ULL, 48ULL, 56ULL, 64ULL}) {
                            uint64_t nxt = readU64(elf, pos + stride) & 0xFFFFFFFFFFFFULL;
                            if (nxt >= ro.addr && nxt + 2 < ro.addr + ro.size &&
                                elf[nxt] == 'v' && elf[nxt + 1] == 'k') {
                                uint64_t start = pos;
                                while (start >= relro.addr + stride) {
                                    uint64_t p = readU64(elf, start - stride) & 0xFFFFFFFFFFFFULL;
                                    if (p >= ro.addr && p + 2 < ro.addr + ro.size &&
                                        elf[p] == 'v' && elf[p + 1] == 'k') {
                                        start -= stride;
                                    } else {
                                        break;
                                    }
                                }
                                uint64_t end = pos;
                                while (end + stride < relro.addr + relro.size) {
                                    uint64_t p = readU64(elf, end + stride) & 0xFFFFFFFFFFFFULL;
                                    if (p >= ro.addr && p + 2 < ro.addr + ro.size &&
                                        elf[p] == 'v' && elf[p + 1] == 'k') {
                                        end += stride;
                                    } else {
                                        break;
                                    }
                                }
                                vk_dispatch_table_rva = start;
                                vk_dispatch_table_stride = stride;
                                vk_dispatch_table_count = (end - start) / stride + 1;
                                for (uint64_t idx = 0; idx < vk_dispatch_table_count; ++idx) {
                                    uint64_t epos = vk_dispatch_table_rva + idx * vk_dispatch_table_stride;
                                    uint64_t s_va = readU64(elf, epos) & 0xFFFFFFFFFFFFULL;
                                    if (s_va >= ro.addr && s_va < ro.addr + ro.size) {
                                        std::string vname(reinterpret_cast<const char *>(&elf[s_va]));
                                        uint64_t c40 = (vk_dispatch_table_stride >= 48 && epos + 48 <= elf.size())
                                                           ? (readU64(elf, epos + 40) & 0xFFFFFFFFFFFFULL)
                                                           : 0ULL;
                                        uint64_t c32 = (epos + 40 <= elf.size())
                                                           ? (readU64(elf, epos + 32) & 0xFFFFFFFFFFFFULL)
                                                           : 0ULL;
                                        uint64_t fva = 0;
                                        if (c40 != 0 && findFuncStart(c40) != 0) fva = findFuncStart(c40);
                                        else if (c32 != 0 && findFuncStart(c32) != 0) fva = findFuncStart(c32);
                                        if (fva != 0 && !vname.empty()) {
                                            addr_by_name[vname] = fva;
                                            vk_dispatch_entries.push_back({vname, fva});
                                        }
                                    }
                                }
                                break;
                            }
                        }
                        break;
                    }
                }
            }

            const char *vk_targets[] = {
                "vkGetInstanceProcAddr",
                "vkGetDeviceProcAddr",
                "vkEnumerateInstanceVersion",
                "vkEnumerateInstanceLayerProperties",
                "vkEnumerateInstanceExtensionProperties",
                "vkEnumeratePhysicalDevices",
                "vkEnumeratePhysicalDeviceGroups",
                "vkGetPhysicalDeviceProperties",
                "vkGetPhysicalDeviceFeatures",
                "vkGetPhysicalDeviceFeatures2",
                "vkGetPhysicalDeviceMemoryProperties",
                "vkGetPhysicalDeviceMemoryProperties2",
                "vkGetPhysicalDeviceQueueFamilyProperties",
                "vkGetPhysicalDeviceQueueFamilyProperties2",
                "vkEnumerateDeviceExtensionProperties",
                "vkEnumerateDeviceLayerProperties",
                "vkGetDeviceQueue",
                "vkGetDeviceQueue2",
                "vkGetBufferMemoryRequirements",
                "vkGetBufferMemoryRequirements2",
                "vkGetBufferDeviceAddress",
                "vkGetImageMemoryRequirements",
                "vkGetImageMemoryRequirements2",
                "vkMapMemory",
                "vkUnmapMemory",
                "vkResetFences",
                "vkDestroyFence",
                "vkDestroyDescriptorSetLayout",
                "vkDestroyPipelineLayout",
                "vkCreateShaderModule",
                "vkDestroyShaderModule",
                "vkCmdSetBlendConstants",
                "vkCmdSetDepthBias",
                "vkCmdSetDepthBounds",
                "vkCmdSetLineWidth",
                "vkCmdSetStencilCompareMask",
                "vkCmdSetStencilReference",
                "vkCmdSetStencilWriteMask",
            };
            for (const char *sym : vk_targets) {
                size_t slen = std::strlen(sym);
                uint64_t str_va = 0;
                for (uint64_t off = 0; off + slen + 1 <= ro.size; ++off) {
                    if ((off == 0 || elf[ro.addr + off - 1] == 0) &&
                        std::memcmp(&elf[ro.addr + off], sym, slen + 1) == 0) {
                        str_va = ro.addr + off;
                        break;
                    }
                }
                if (str_va != 0) {
                    for (uint64_t pos = 0; pos + 48 <= relro.size; pos += 8) {
                        uint64_t val = readU64(elf, relro.addr + pos) & 0xFFFFFFFFFFFFULL;
                        if (val == str_va) {
                            uint64_t cand40 = readU64(elf, relro.addr + pos + 40) & 0xFFFFFFFFFFFFULL;
                            uint64_t cand32 = readU64(elf, relro.addr + pos + 32) & 0xFFFFFFFFFFFFULL;
                            uint64_t fva = 0;
                            if (findFuncStart(cand40) != 0) fva = findFuncStart(cand40);
                            else if (findFuncStart(cand32) != 0) fva = findFuncStart(cand32);
                            if (fva != 0) {
                                addr_by_name[sym] = fva;
                                break;
                            }
                        }
                    }
                }
            }
        }

        // 3. Discover mali_gpu_props_get and /dev/mali0 kbase JM & CSF UAPI wrapper functions
        if (sections.count(".text")) {
            auto txt = sections[".text"];
            uint64_t prev_hit = 0;
            uint32_t w1_val = 0;
            uint64_t w1_pc = 0;
            const std::pair<uint32_t, const char*> kbase_ioctl_sigs[] = {
                {0xc0048034U, "kbase_version_check_csf"},
                {0xc0048036U, "kbase_version_check_reserved"},
                {0xc0018036U, "kbase_version_check_reserved"},
                {0x40048001U, "kbase_set_flags"},
                {0x40108002U, "kbase_job_submit"},
                {0x4010801cU, "kbase_soft_event_update"},
                {0x4018800eU, "kbase_mem_jit_init"},
                {0x40088026U, "kbase_mem_exec_init"},
                {0xc040803bU, "kbase_mem_alloc"},
                {0xc0208005U, "kbase_mem_alloc"},
                {0x40088007U, "kbase_mem_free"},
                {0xc0108006U, "kbase_mem_query"},
                {0x40108014U, "kbase_mem_commit"},
                {0xc0208015U, "kbase_mem_alias"},
                {0xc0188016U, "kbase_mem_import"},
                {0x40188017U, "kbase_mem_flags_change"},
                {0x4020800fU, "kbase_mem_sync"},
                {0xc0188033U, "kbase_cs_get_glb_iface"},
                {0x40108024U, "kbase_cs_queue_register"},
                {0x40288028U, "kbase_cs_queue_register_ex"},
                {0x40088029U, "kbase_cs_queue_terminate"},
                {0xc0108027U, "kbase_cs_queue_bind"},
                {0x40088025U, "kbase_cs_queue_kick"},
                {0xc028803aU, "kbase_cs_queue_group_create"},
                {0x4008802bU, "kbase_cs_queue_group_terminate"},
                {0xc0188030U, "kbase_cs_tiler_heap_init"},
                {0x40088031U, "kbase_cs_tiler_heap_term"},
                {0x8008802dU, "kbase_kcpu_queue_create"},
                {0x4008802eU, "kbase_kcpu_queue_delete"},
                {0x4010802fU, "kbase_kcpu_queue_enqueue"},
            };
            for (uint64_t pc = txt.addr; pc + 4 <= txt.addr + txt.size; pc += 4) {
                uint32_t w = readU32(elf, pc);
                if (w == 0x72A80201U) {
                    if (prev_hit != 0 && (pc - prev_hit) == 0x34 && !addr_by_name.count("mali_gpu_props_get")) {
                        uint64_t fst = findFuncStart(pc);
                        if (fst != 0) addr_by_name["mali_gpu_props_get"] = fst;
                    }
                    prev_hit = pc;
                }
                // Check for single-instruction MOVZ W1, #0x8004 (KBASE_IOCTL_POST_TERM = 0x00008004)
                if (w == 0x52900081U && !addr_by_name.count("kbase_post_term")) {
                    uint64_t fst = findFuncStart(pc);
                    if (fst != 0 && func_by_addr.count(fst) && func_by_addr[fst].second <= 0x60) {
                        addr_by_name["kbase_post_term"] = fst;
                    }
                }
                // Check for single-instruction MOVZ W1, #0x802c (KBASE_IOCTL_CS_EVENT_SIGNAL = 0x0000802c)
                if (w == 0x52900581U && !addr_by_name.count("kbase_cs_event_signal")) {
                    uint64_t fst = findFuncStart(pc);
                    if (fst != 0 && func_by_addr.count(fst) && func_by_addr[fst].second <= 0x80) {
                        addr_by_name["kbase_cs_event_signal"] = fst;
                    }
                }
                if ((w & 0x7F80001FU) == 0x52800001U) {
                    unsigned hw = (w >> 21) & 3U;
                    uint32_t imm16 = (w >> 5) & 0xFFFFU;
                    w1_val = imm16 << (hw * 16);
                    w1_pc = pc;
                } else if ((w & 0x7F80001FU) == 0x72800001U && pc - w1_pc <= 24) {
                    unsigned hw = (w >> 21) & 3U;
                    uint32_t imm16 = (w >> 5) & 0xFFFFU;
                    w1_val = (w1_val & ~(0xFFFFU << (hw * 16))) | (imm16 << (hw * 16));
                    for (const auto &sig : kbase_ioctl_sigs) {
                        if (w1_val == sig.first && !addr_by_name.count(sig.second)) {
                            uint64_t fst = findFuncStart(pc);
                            if (fst != 0) {
                                // For kbase_mem_free (0x40088007) and kbase_mem_query (0xc0188006),
                                // ensure we pick the standalone kbase wrapper (sz <= 0x100) rather than kbase_mem_alloc
                                if ((sig.first == 0x40088007U || sig.first == 0xc0108006U) &&
                                    func_by_addr.count(fst) && func_by_addr[fst].second > 0x100) {
                                    continue;
                                }
                                addr_by_name[sig.second] = fst;
                            }
                        }
                    }
                }
            }
            // In JM drivers (r26p0, r49p1_v4), kbase_version_check_jm (0xc0048000) immediately precedes kbase_set_flags
            if (addr_by_name.count("kbase_set_flags") && !addr_by_name.count("kbase_version_check_csf")) {
                uint64_t sf = addr_by_name["kbase_set_flags"];
                for (uint64_t back = 4; back <= 32 && sf >= back; back += 4) {
                    uint64_t prev_fn = findFuncStart(sf - back);
                    if (prev_fn != 0 && prev_fn < sf && (sf - prev_fn) <= 0x80) {
                        addr_by_name["kbase_version_check_jm"] = prev_fn;
                        break;
                    }
                }
            }
            // Auto-detect OSU_CONFIG_CPU_PAGE_SIZE_LOG2 global (.bss RVA) referenced inside kbase_cs_queue_bind or kbase_mem_alloc
            if (addr_by_name.count("kbase_cs_queue_bind")) {
                uint64_t bstart = addr_by_name["kbase_cs_queue_bind"];
                uint64_t bsz = func_by_addr.count(bstart) ? func_by_addr[bstart].second : 0x128;
                const auto &mc_dec = AArch64MCDecoder::instance();
                for (uint64_t pc = bstart; pc + 8 <= bstart + bsz; pc += 4) {
                    const auto d0 = mc_dec.decode(pc, readU32(elf, pc));
                    const auto d1 = mc_dec.decode(pc + 4, readU32(elf, pc + 4));
                    if (d0.kind == AArch64OpcodeKind::Adrp &&
                        d1.kind == AArch64OpcodeKind::AddSubImm && d1.is_64bit && !d1.is_sub && !d1.sets_flags) {
                        const unsigned rd0 = d0.operandRegIndex(0);
                        if (rd0 == d1.operandRegIndex(0) && rd0 == d1.operandRegIndex(1)) {
                            kbase_page_shift_rva = d0.adrpTargetRva() + d1.addSubImmValue();
                            break;
                        }
                    }
                }
            }
            if (kbase_page_shift_rva == 0 && addr_by_name.count("kbase_mem_alloc")) {
                uint64_t mstart = addr_by_name["kbase_mem_alloc"];
                uint64_t msz = func_by_addr.count(mstart) ? func_by_addr[mstart].second : 0x230;
                const auto &mc_dec = AArch64MCDecoder::instance();
                for (uint64_t pc = mstart; pc + 24 <= mstart + msz; pc += 4) {
                    const auto d0 = mc_dec.decode(pc, readU32(elf, pc));
                    if (d0.kind == AArch64OpcodeKind::Adrp) {
                        const unsigned rd0 = d0.operandRegIndex(0);
                        const uint64_t page = d0.adrpTargetRva();
                        for (uint64_t p2 = pc + 4; p2 <= pc + 24 && p2 + 8 <= mstart + msz; p2 += 4) {
                            const auto d1 = mc_dec.decode(p2, readU32(elf, p2));
                            if (d1.kind == AArch64OpcodeKind::LoadImmUnsigned && d1.mem_access_bytes == 8U &&
                                d1.operandRegIndex(1) == rd0 && d1.operandRegIndex(0) == rd0) {
                                const auto d2 = mc_dec.decode(p2 + 4, readU32(elf, p2 + 4));
                                const auto d3 = mc_dec.decode(p2 + 8, readU32(elf, p2 + 8));
                                auto is_ldr_w_self = [&](const DecodedAArch64Insn &di) {
                                    return di.kind == AArch64OpcodeKind::LoadImmUnsigned && di.mem_access_bytes == 4U &&
                                           !di.is_signed_load && di.operandRegIndex(0) == rd0 && di.operandRegIndex(1) == rd0;
                                };
                                if (is_ldr_w_self(d2) || is_ldr_w_self(d3)) {
                                    const uint64_t got_addr = page + d1.memImmOffsetBytes();
                                    if (got_addr + 8 <= elf.size()) {
                                        kbase_page_shift_rva = readU64(elf, got_addr) & 0xFFFFFFFFFFFFULL;
                                        break;
                                    }
                                }
                            }
                        }
                        if (kbase_page_shift_rva != 0) break;
                    }
                }
            }
        }
    }

void ELF64LoaderAndCallGraphPass::computeClosure() {
        // Always include all PLT entries in closure_plts so g_aot_plt_table
        // has a deterministic 398-slot layout across minimal, full, and JIT modes.
        closure_plts = plt_map;
        std::deque<uint64_t> q;
        for (const char *sym : {
                "cmpbe_v2_deserialize_MBS2_to_C",
                "cmpbe_v2_init_options",
                "cmpbe_v2_set_option_value",
                "cmpbe_v2_free_compilation_result",
                "cmpbe_v2_compile_multiple_shaders",
                "cmpbe_v2_compile_single_shader",
                "cmpbe_blend_shadergen_generate_shader",
                "cmpbep_v2_get_variant_info",
                "cmpbe_has_robustness",
                "cmpbep_shutdown_llvm",
                "vk_hal_open",
                "vkGetInstanceProcAddr",
                "vkGetDeviceProcAddr",
                "vkEnumerateInstanceVersion",
                "vkEnumerateInstanceLayerProperties",
                "vkEnumerateInstanceExtensionProperties",
                "vkEnumeratePhysicalDevices",
                "vkEnumeratePhysicalDeviceGroups",
                "vkGetPhysicalDeviceProperties",
                "vkGetPhysicalDeviceFeatures",
                "vkGetPhysicalDeviceFeatures2",
                "vkGetPhysicalDeviceMemoryProperties",
                "vkGetPhysicalDeviceMemoryProperties2",
                "vkGetPhysicalDeviceQueueFamilyProperties",
                "vkGetPhysicalDeviceQueueFamilyProperties2",
                "vkEnumerateDeviceExtensionProperties",
                "vkEnumerateDeviceLayerProperties",
                "vkGetDeviceQueue",
                "vkGetDeviceQueue2",
                "vkGetBufferMemoryRequirements",
                "vkGetBufferMemoryRequirements2",
                "vkGetBufferDeviceAddress",
                "vkGetImageMemoryRequirements",
                "vkGetImageMemoryRequirements2",
                "vkMapMemory",
                "vkUnmapMemory",
                "vkResetFences",
                "vkDestroyFence",
                "vkDestroyDescriptorSetLayout",
                "vkDestroyPipelineLayout",
                "vkCreateShaderModule",
                "vkDestroyShaderModule",
                "vkCmdSetBlendConstants",
                "vkCmdSetDepthBias",
                "vkCmdSetDepthBounds",
                "vkCmdSetLineWidth",
                "vkCmdSetStencilCompareMask",
                "vkCmdSetStencilReference",
                "vkCmdSetStencilWriteMask",
                "mali_gpu_props_get",
                "kbase_version_check_csf",
                "kbase_version_check_jm",
                "kbase_version_check_reserved",
                "kbase_set_flags",
                "kbase_job_submit",
                "kbase_post_term",
                "kbase_soft_event_update",
                "kbase_mem_jit_init",
                "kbase_mem_exec_init",
                "kbase_mem_alloc",
                "kbase_mem_free",
                "kbase_mem_query",
                "kbase_mem_commit",
                "kbase_mem_alias",
                "kbase_mem_import",
                "kbase_mem_flags_change",
                "kbase_mem_sync",
                "kbase_cs_get_glb_iface",
                "kbase_cs_event_signal",
                "kbase_cs_queue_register",
                "kbase_cs_queue_register_ex",
                "kbase_cs_queue_terminate",
                "kbase_cs_queue_bind",
                "kbase_cs_queue_kick",
                "kbase_cs_queue_group_create",
                "kbase_cs_queue_group_terminate",
                "kbase_cs_tiler_heap_init",
                "kbase_cs_tiler_heap_term",
                "kbase_kcpu_queue_create",
                "kbase_kcpu_queue_delete",
                "kbase_kcpu_queue_enqueue",
             }) {
            if (addr_by_name.count(sym)) {
                uint64_t st = findFuncStart(addr_by_name[sym]);
                q.push_back(st ? st : addr_by_name[sym]);
            }
        }
        if (seed_all_dynsyms) {
            for (const auto &kv : addr_by_name) {
                uint64_t st = findFuncStart(kv.second);
                uint64_t cand = st ? st : kv.second;
                if (isExecAddr(cand)) q.push_back(cand);
            }
        }
        // Seed all DT_INIT_ARRAY (.init_array) constructors (e.g. 399 entries in r54p3)
        if (sections.count(".init_array")) {
            auto ia_sec = sections[".init_array"];
            size_t count = static_cast<size_t>(ia_sec.size / 8);
            init_array_funcs.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                uint64_t va = ia_sec.addr + i * 8ULL;
                if (va + 8 > elf.size()) break;
                uint64_t raw_ptr = readU64(elf, va);
                uint64_t rva = (raw_ptr >= image_base) ? (raw_ptr - image_base) : (raw_ptr & 0xFFFFFFFFFFFFULL);
                if (!isExecAddr(rva)) continue;
                uint64_t st = findFuncStart(rva);
                uint64_t cand = st ? st : rva;
                init_array_funcs.push_back(cand);
                q.push_back(cand);
            }
        }
        if (!cmpbe_only) {
            for (const auto &vk_ent : vk_dispatch_entries) {
                uint64_t faddr = findFuncStart(vk_ent.second);
                if (faddr == 0) faddr = vk_ent.second;
                if (isExecAddr(faddr)) q.push_back(faddr);
            }
        }

        // Check environment overrides for closure_mode, closure_depth, and seed_file
        if (!seed_all_dynsyms) {
            if (const char *env_cm = std::getenv("MALI_AOT_CLOSURE_MODE")) {
                if (env_cm[0] != '\0') closure_mode = env_cm;
            } else if (const char *env_fc = std::getenv("MALI_AOT_FULL_CLOSURE")) {
                if (std::strcmp(env_fc, "1") == 0) closure_mode = "full";
                else if (std::strcmp(env_fc, "0") == 0) closure_mode = "minimal";
            }
            if (const char *env_cd = std::getenv("MALI_AOT_CLOSURE_DEPTH")) {
                if (env_cd[0] != '\0') closure_depth = std::atoi(env_cd);
            }
            if (seed_file.empty()) {
                if (const char *env_sf = std::getenv("MALI_AOT_SEED_FILE")) {
                    if (env_sf[0] != '\0') seed_file = env_sf;
                }
            }
        } else {
            closure_mode = "full";
        }

        if (!seed_all_dynsyms && closure_mode == "minimal") {
            std::set<uint64_t> visited;
            std::deque<std::pair<uint64_t, int>> dq;

            // 1. Walk full direct BL/B closure of .init_array constructors (~150 functions)
            //    so DT_INIT_ARRAY completes natively before main Vulkan dispatch.
            std::deque<uint64_t> ia_q(init_array_funcs.begin(), init_array_funcs.end());
            while (!ia_q.empty()) {
                uint64_t faddr = ia_q.front();
                ia_q.pop_front();
                if (plt_map.count(faddr)) continue;
                uint64_t fstart = findFuncStart(faddr);
                if (fstart != 0) faddr = fstart;
                if (!isExecAddr(faddr) || !visited.insert(faddr).second) continue;
                uint64_t fsize = getFuncExtent(faddr);
                const auto &mc_dec = AArch64MCDecoder::instance();
                for (uint64_t off = 0; off < fsize; off += 4) {
                    const uint64_t pc = faddr + off;
                    const auto d = mc_dec.decode(pc, readU32(elf, pc));
                    if ((d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) &&
                        d.has_branch_target) {
                        const uint64_t target = d.branch_target;
                        if (!plt_map.count(target) &&
                            (d.kind == AArch64OpcodeKind::BranchLink || !(target >= faddr && target < faddr + fsize))) {
                            uint64_t tst = findFuncStart(target);
                            uint64_t cand = tst ? tst : target;
                            if (!visited.count(cand)) ia_q.push_back(cand);
                        }
                    }
                }
            }

            // 2. Seed core vk*, kbase_*, and cmpbe_* entrypoints up to closure_depth
            for (uint64_t seed_rva : q) {
                uint64_t fstart = findFuncStart(seed_rva);
                uint64_t cand = fstart ? fstart : seed_rva;
                if (isExecAddr(cand)) {
                    dq.push_back({cand, 0});
                }
            }
            core_seed_count = visited.size() + dq.size();

            // 2b. Load bootstrap seeds (recovered passes + host-dispatched RVAs) and close them transitively.
            if (!bootstrap_seeds_file.empty()) {
                std::ifstream bf(bootstrap_seeds_file);
                std::string line;
                while (std::getline(bf, line)) {
                    size_t p = 0;
                    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) p++;
                    if (p >= line.size() || line[p] == '#') continue;
                    char *endp = nullptr;
                    uint64_t val = std::strtoull(line.c_str() + p, &endp, 0);
                    if (endp == line.c_str() + p || val == 0) continue;
                    if (val >= image_base) val -= image_base;
                    if (!isExecAddr(val)) continue;
                    dq.push_back({val, 0});
                    uint64_t fst = findFuncStart(val);
                    if (fst != 0 && fst != val) dq.push_back({fst, 0});
                }
            }

            // 3. Load incremental seed profile (unhandled_jit.txt / aot_seeds.txt) if provided
            int seed_extra_depth = 0;
            if (const char *env_sd = std::getenv("MALI_AOT_SEED_DEPTH")) {
                if (env_sd[0] != '\0') seed_extra_depth = std::atoi(env_sd);
            }
            if (!seed_file.empty()) {
                std::ifstream sf(seed_file);
                std::string line;
                while (std::getline(sf, line)) {
                    size_t p = 0;
                    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) p++;
                    if (p >= line.size() || line[p] == '#') continue;
                    char *endp = nullptr;
                    uint64_t val = std::strtoull(line.c_str() + p, &endp, 0);
                    if (endp == line.c_str() + p || val == 0) continue;
                    if (val >= image_base) val -= image_base;
                    if (!isExecAddr(val)) continue;
                    seed_file_loaded_count++;
                    int start_d = (closure_depth >= 0) ? std::max(0, closure_depth - seed_extra_depth) : 0;
                    dq.push_back({val, start_d});
                    uint64_t fst = findFuncStart(val);
                    if (fst != 0 && fst != val) {
                        dq.push_back({fst, start_d});
                    }
                }
            }

            while (!dq.empty()) {
                auto [faddr, depth] = dq.front();
                dq.pop_front();
                if (plt_map.count(faddr)) continue;
                if (!isExecAddr(faddr)) continue;
                bool is_new = visited.insert(faddr).second;
                uint64_t fstart = findFuncStart(faddr);
                if (fstart != 0 && fstart != faddr) {
                    visited.insert(fstart);
                }
                if (!is_new && depth > 0) continue;
                if (closure_depth >= 0 && depth >= closure_depth) continue;

                uint64_t fsize = getFuncExtent(faddr);
                const auto &mc_dec = AArch64MCDecoder::instance();
                for (uint64_t off = 0; off < fsize; off += 4) {
                    const uint64_t pc = faddr + off;
                    const auto d = mc_dec.decode(pc, readU32(elf, pc));
                    if (!d.has_branch_target) continue;
                    const uint64_t target = d.branch_target;
                    if (d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) {
                        if (!plt_map.count(target) &&
                            (d.kind == AArch64OpcodeKind::BranchLink || !(target >= faddr && target < faddr + fsize))) {
                            uint64_t tst = findFuncStart(target);
                            uint64_t cand = tst ? tst : target;
                            if (!visited.count(cand)) {
                                dq.push_back({cand, depth + 1});
                            }
                        }
                    } else if (d.is_conditional_branch) {
                        if (target != 0 && !(target >= faddr && target < faddr + fsize) && !plt_map.count(target)) {
                            uint64_t tst = findFuncStart(target);
                            uint64_t cand = tst ? tst : target;
                            if (!visited.count(cand)) {
                                dq.push_back({cand, depth + 1});
                            }
                        }
                    }
                }
            }
            closure_funcs.assign(visited.begin(), visited.end());
            return;
        }

        for (uint64_t slot : relocated_data_slots) {
            if (slot + 8 <= elf.size()) {
                uint64_t ptr = readU64(elf, slot) & 0xFFFFFFFFFFFFULL;
                if (func_by_addr.count(ptr)) q.push_back(ptr);
            }
        }
        std::set<uint64_t> visited;
        std::set<uint64_t> scanned_vtables;
        uint64_t relro_lo = 0, relro_hi = 0;
        if (sections.count(".data.rel.ro")) {
            relro_lo = sections[".data.rel.ro"].offset;
            relro_hi = relro_lo + sections[".data.rel.ro"].size;
        }
        std::set<uint64_t> vtable_seeded_funcs;
        auto seedVtableSlots = [&](uint64_t base_addr) {
            if (base_addr == 0 || (base_addr & 7ULL) != 0 || isExecAddr(base_addr)) return;
            if (!scanned_vtables.insert(base_addr).second) return;
            if (relocated_data_slots.count(base_addr)) {
                uint64_t first_ptr = readU64(elf, base_addr) & 0xFFFFFFFFFFFFULL;
                if (func_by_addr.count(first_ptr)) {
                    for (uint64_t slot = base_addr; slot < base_addr + 0x400ULL && slot + 8 <= elf.size(); slot += 8) {
                        if (!relocated_data_slots.count(slot)) break;
                        uint64_t ptr = readU64(elf, slot) & 0xFFFFFFFFFFFFULL;
                        if (!func_by_addr.count(ptr)) break;
                        if (!visited.count(ptr) && vtable_seeded_funcs.insert(ptr).second) q.push_back(ptr);
                    }
                    return;
                }
            }
            if (base_addr >= relro_lo && base_addr < relro_hi) {
                // Also handle struct/opcode tables in .data.rel.ro (e.g. SPIR-V opcode table)
                for (uint64_t slot = base_addr; slot < std::min<uint64_t>(relro_hi, base_addr + 0x3000ULL) && slot + 8 <= elf.size(); slot += 8) {
                    if (!relocated_data_slots.count(slot)) continue;
                    uint64_t ptr = readU64(elf, slot) & 0xFFFFFFFFFFFFULL;
                    if (func_by_addr.count(ptr) && !visited.count(ptr) && vtable_seeded_funcs.insert(ptr).second) {
                        q.push_back(ptr);
                    }
                }
            }
        };
        while (!q.empty()) {
            uint64_t faddr = q.front();
            q.pop_front();
            if (visited.count(faddr)) continue;
            if (plt_map.count(faddr)) {
                closure_plts[faddr] = plt_map[faddr];
                continue;
            }
            uint64_t fstart = findFuncStart(faddr);
            if (fstart != 0 && fstart != faddr) {
                if (!visited.count(fstart)) q.push_back(fstart);
                continue;
            }
            visited.insert(faddr);
            uint64_t fsize = func_by_addr.count(faddr) ? func_by_addr[faddr].second : 4;
            if (fsize == 0) fsize = 4;
            bool follow_adrp_refs = (!addr_by_name.count("vk_hal_open") || faddr != addr_by_name["vk_hal_open"]);
            std::map<unsigned, uint64_t> regs_page;
            for (uint64_t off = 0; off < fsize; off += 4) {
                const uint64_t pc = faddr + off;
                const auto d = AArch64MCDecoder::instance().decode(pc, readU32(elf, pc));
                if ((d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) &&
                    d.has_branch_target) {
                    const uint64_t target = d.branch_target;
                    if (plt_map.count(target)) {
                        closure_plts[target] = plt_map[target];
                    } else if (d.kind == AArch64OpcodeKind::BranchLink || !(target >= faddr && target < faddr + fsize)) {
                        uint64_t tst = findFuncStart(target);
                        uint64_t cand = tst ? tst : target;
                        if (!visited.count(cand)) q.push_back(cand);
                    }
                }
                if (!follow_adrp_refs) continue;
                if (d.kind == AArch64OpcodeKind::Adr) {
                    const uint64_t tgt = d.adrTargetRva();
                    if (func_by_addr.count(tgt) && !visited.count(tgt)) q.push_back(tgt);
                } else if (d.kind == AArch64OpcodeKind::Adrp) {
                    regs_page[d.operandRegIndex(0)] = d.adrpTargetRva();
                } else if (d.kind == AArch64OpcodeKind::AddSubImm && d.is_64bit && !d.is_sub && !d.sets_flags) {
                    const unsigned rn = d.operandRegIndex(1);
                    if (regs_page.count(rn)) {
                        const uint64_t tgt = regs_page[rn] + d.addSubImmValue();
                        if (func_by_addr.count(tgt) && !visited.count(tgt)) {
                            if (vtable_seeded_funcs.count(faddr)) vtable_seeded_funcs.insert(tgt);
                            q.push_back(tgt);
                        } else if (!vtable_seeded_funcs.count(faddr)) {
                            seedVtableSlots(tgt);
                        }
                    }
                } else if (d.kind == AArch64OpcodeKind::LoadImmUnsigned && d.mem_access_bytes == 8U) {
                    const unsigned rn = d.operandRegIndex(1);
                    if (regs_page.count(rn)) {
                        const uint64_t got_addr = regs_page[rn] + d.memImmOffsetBytes();
                        if (got_addr + 8 <= elf.size()) {
                            uint64_t ptr_val = readU64(elf, got_addr) & 0xFFFFFFFFFFFFULL;
                            if (func_by_addr.count(ptr_val) && !visited.count(ptr_val)) q.push_back(ptr_val);
                        }
                    }
                }
            }
        }
        // Also compute the full transitive BL/B closure of all discovered Vulkan 1.3 dispatch table entrypoints
        // (all 456 vk* functions in r54p3 / 362 in r44p1 / etc.) across the Vulkan ICD, CMPBE, Kbase, and OSU layers.
        uint64_t min_vk_rva = ~0ULL, max_vk_rva = 0ULL;
        std::deque<uint64_t> vk_q;
        for (const auto &vk_ent : vk_dispatch_entries) {
            uint64_t faddr = findFuncStart(vk_ent.second);
            if (faddr == 0) faddr = vk_ent.second;
            if (!isExecAddr(faddr)) continue;
            if (faddr < min_vk_rva) min_vk_rva = faddr;
            if (faddr > max_vk_rva) max_vk_rva = faddr;
            vk_q.push_back(faddr);
        }
        uint64_t vk_lo = (min_vk_rva > 0x20000ULL) ? (min_vk_rva - 0x20000ULL) : 0ULL;
        uint64_t vk_hi = max_vk_rva + 0x120000ULL;
        uint64_t kbase_anchor = addr_by_name.count("kbase_mem_alloc") ? addr_by_name["kbase_mem_alloc"]
                              : (addr_by_name.count("mali_gpu_props_get") ? addr_by_name["mali_gpu_props_get"] : 0ULL);
        uint64_t kb_lo = (kbase_anchor > 0x20000ULL) ? (kbase_anchor - 0x20000ULL) : 0ULL;
        uint64_t kb_hi = kbase_anchor ? (kbase_anchor + 0x30000ULL) : 0ULL;
        const char *env_full = std::getenv("MALI_AOT_FULL_CLOSURE");
        bool lift_full_closure = (!env_full || std::strcmp(env_full, "0") != 0);
        while (!vk_q.empty()) {
            uint64_t faddr = vk_q.front();
            vk_q.pop_front();
            if (visited.count(faddr)) continue;
            if (plt_map.count(faddr)) {
                closure_plts[faddr] = plt_map[faddr];
                continue;
            }
            uint64_t fstart = findFuncStart(faddr);
            if (fstart != 0 && fstart != faddr) {
                if (!visited.count(fstart)) vk_q.push_back(fstart);
                continue;
            }
            if (!isExecAddr(faddr)) continue;
            visited.insert(faddr);
            uint64_t fsize = func_by_addr.count(faddr) ? func_by_addr[faddr].second : 4;
            if (fsize == 0) fsize = 4;
            for (uint64_t off = 0; off < fsize; off += 4) {
                const uint64_t pc = faddr + off;
                const auto d = AArch64MCDecoder::instance().decode(pc, readU32(elf, pc));
                if ((d.kind == AArch64OpcodeKind::BranchLink || d.kind == AArch64OpcodeKind::BranchUncond) &&
                    d.has_branch_target) {
                    const uint64_t target = d.branch_target;
                    if (plt_map.count(target)) {
                        closure_plts[target] = plt_map[target];
                    } else if (d.kind == AArch64OpcodeKind::BranchLink || !(target >= faddr && target < faddr + fsize)) {
                        uint64_t tst = findFuncStart(target);
                        uint64_t cand = tst ? tst : target;
                        bool in_vk_or_kb = (cand >= vk_lo && cand <= vk_hi) || (kb_hi > 0 && cand >= kb_lo && cand <= kb_hi) || (cand >= 0x01ad0000ULL && cand <= 0x02f21ab0ULL);
                        if (!visited.count(cand) && (lift_full_closure || in_vk_or_kb)) {
                            vk_q.push_back(cand);
                        }
                    }
                } else if (d.is_conditional_branch && d.has_branch_target) {
                    const uint64_t cond_target = d.branch_target;
                    if (cond_target != 0 && !(cond_target >= faddr && cond_target < faddr + fsize)) {
                        if (plt_map.count(cond_target)) {
                            closure_plts[cond_target] = plt_map[cond_target];
                        } else {
                            uint64_t tst = findFuncStart(cond_target);
                            uint64_t cand = tst ? tst : cond_target;
                            bool in_vk_or_kb = (cand >= vk_lo && cand <= vk_hi) || (kb_hi > 0 && cand >= kb_lo && cand <= kb_hi) || (cand >= 0x01ad0000ULL && cand <= 0x02f21ab0ULL);
                            if (!visited.count(cand) && (lift_full_closure || in_vk_or_kb)) {
                                vk_q.push_back(cand);
                            }
                        }
                    }
                }
            }
        }
        closure_funcs.assign(visited.begin(), visited.end());
    }


void ELF64LoaderAndCallGraphPass::loadDwarfDebugLines() {
        if (raw.size() < sizeof(Elf64_Ehdr)) return;
        const auto *eh = reinterpret_cast<const Elf64_Ehdr *>(raw.data());
        if (eh->e_shoff == 0 || eh->e_shstrndx >= eh->e_shnum) return;
        if (eh->e_shoff + static_cast<uint64_t>(eh->e_shnum) * sizeof(Elf64_Shdr) > raw.size()) return;
        bool found_debug_line = false;
        const auto *shdrs = reinterpret_cast<const Elf64_Shdr *>(raw.data() + eh->e_shoff);
        if (shdrs[eh->e_shstrndx].sh_offset + shdrs[eh->e_shstrndx].sh_size > raw.size()) return;
        const char *shstr = reinterpret_cast<const char *>(raw.data() + shdrs[eh->e_shstrndx].sh_offset);
        size_t shstr_sz = shdrs[eh->e_shstrndx].sh_size;
        for (uint16_t i = 0; i < eh->e_shnum; ++i) {
            if (shdrs[i].sh_name < shstr_sz && std::strcmp(shstr + shdrs[i].sh_name, ".debug_line") == 0) {
                found_debug_line = true;
                break;
            }
        }
        if (!found_debug_line) return;

        auto mem = llvm::MemoryBuffer::getMemBuffer(
            llvm::StringRef(reinterpret_cast<const char *>(raw.data()), raw.size()),
            "", /*RequiresNullTerminator=*/false);
        auto obj_or_err = llvm::object::ObjectFile::createObjectFile(mem->getMemBufferRef());
        if (!obj_or_err) {
            llvm::consumeError(obj_or_err.takeError());
            return;
        }
        auto ctx = llvm::DWARFContext::create(*obj_or_err.get());
        if (!ctx) return;

        for (uint64_t faddr : closure_funcs) {
            uint64_t fsize = getFuncExtent(faddr);
            if (fsize == 0) fsize = 4;
            for (uint64_t pc = faddr; pc < faddr + fsize; pc += 4) {
                llvm::object::SectionedAddress sa{pc, llvm::object::SectionedAddress::UndefSection};
                auto info = ctx->getLineInfoForAddress(sa);
                if (info && info->Line != 0 && !info->FileName.empty() && info->FileName != "<invalid>") {
                    dwarf_lines[pc] = ultrs::llvm_ir::Module::DebugLocInfo{info->FileName, info->Line, info->Column};
                    has_dwarf_lines = true;
                }
            }
        }
    }

void ELF64LoaderAndCallGraphPass::detectCtxMallocOffset() {
        if (!addr_by_name.count("cmpbe_v2_deserialize_MBS2_to_C")) return;
        uint64_t entry = addr_by_name["cmpbe_v2_deserialize_MBS2_to_C"];
        const auto &mc_dec = AArch64MCDecoder::instance();
        for (uint64_t off = 0; off < 64; off += 4) {
            const auto d = mc_dec.decode(entry + off, readU32(elf, entry + off));
            if (d.valid && d.opcode_name == "LDPXi" && d.operandRegIndex(2) == 0U) {
                ctx_malloc_offset = static_cast<uint64_t>(d.operandImm(3)) * 8ULL;
                break;
            }
        }
    }

} // namespace mali_bionic
