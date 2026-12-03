#include "mali_domain_entry_discovery.hpp"

#include "lifting/aarch64_mc_decoder.hpp"
#include "lifting/elf_callgraph.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace mali_bionic {

void discoverMaliVulkanAndKbaseEntries(ELF64LoaderAndCallGraphPass& loader) {
        // 1. Discover vk_hal_open from Android HAL Module Info (HMI->methods->open)
        if (loader.hmi_rva != 0 && loader.hmi_rva + 40 <= loader.elf.size()) {
            uint64_t methods_ptr = readU64(loader.elf, loader.hmi_rva + 32) & 0xFFFFFFFFFFFFULL;
            if (methods_ptr != 0 && methods_ptr + 8 <= loader.elf.size()) {
                uint64_t open_fn = readU64(loader.elf, methods_ptr) & 0xFFFFFFFFFFFFULL;
                uint64_t fst = loader.findFuncStart(open_fn);
                if (fst != 0) loader.addr_by_name["vk_hal_open"] = fst;
            }
        }

        // 2. Discover full .data.rel.ro Vulkan ICD dispatch table & core Vulkan entry points
        if (loader.sections.count(".rodata") && loader.sections.count(".data.rel.ro")) {
            auto ro = loader.sections[".rodata"];
            auto relro = loader.sections[".data.rel.ro"];
            const char *anchor = "vkCreateInstance";
            size_t alen = std::strlen(anchor);
            uint64_t anchor_va = 0;
            for (uint64_t off = 0; off + alen + 1 <= ro.size; ++off) {
                if ((off == 0 || loader.elf[ro.addr + off - 1] == 0) &&
                    std::memcmp(&loader.elf[ro.addr + off], anchor, alen + 1) == 0) {
                    anchor_va = ro.addr + off;
                    break;
                }
            }
            if (anchor_va != 0) {
                for (uint64_t pos = relro.addr; pos + 64 <= relro.addr + relro.size; pos += 8) {
                    uint64_t val = readU64(loader.elf, pos) & 0xFFFFFFFFFFFFULL;
                    if (val == anchor_va) {
                        for (uint64_t stride : {40ULL, 48ULL, 56ULL, 64ULL}) {
                            uint64_t nxt = readU64(loader.elf, pos + stride) & 0xFFFFFFFFFFFFULL;
                            if (nxt >= ro.addr && nxt + 2 < ro.addr + ro.size &&
                                loader.elf[nxt] == 'v' && loader.elf[nxt + 1] == 'k') {
                                uint64_t start = pos;
                                while (start >= relro.addr + stride) {
                                    uint64_t p = readU64(loader.elf, start - stride) & 0xFFFFFFFFFFFFULL;
                                    if (p >= ro.addr && p + 2 < ro.addr + ro.size &&
                                        loader.elf[p] == 'v' && loader.elf[p + 1] == 'k') {
                                        start -= stride;
                                    } else {
                                        break;
                                    }
                                }
                                uint64_t end = pos;
                                while (end + stride < relro.addr + relro.size) {
                                    uint64_t p = readU64(loader.elf, end + stride) & 0xFFFFFFFFFFFFULL;
                                    if (p >= ro.addr && p + 2 < ro.addr + ro.size &&
                                        loader.elf[p] == 'v' && loader.elf[p + 1] == 'k') {
                                        end += stride;
                                    } else {
                                        break;
                                    }
                                }
                                loader.vk_dispatch_table_rva = start;
                                loader.vk_dispatch_table_stride = stride;
                                loader.vk_dispatch_table_count = (end - start) / stride + 1;
                                for (uint64_t idx = 0; idx < loader.vk_dispatch_table_count; ++idx) {
                                    uint64_t epos = loader.vk_dispatch_table_rva + idx * loader.vk_dispatch_table_stride;
                                    uint64_t s_va = readU64(loader.elf, epos) & 0xFFFFFFFFFFFFULL;
                                    if (s_va >= ro.addr && s_va < ro.addr + ro.size) {
                                        std::string vname(reinterpret_cast<const char *>(&loader.elf[s_va]));
                                        uint64_t c40 = (loader.vk_dispatch_table_stride >= 48 && epos + 48 <= loader.elf.size())
                                                           ? (readU64(loader.elf, epos + 40) & 0xFFFFFFFFFFFFULL)
                                                           : 0ULL;
                                        uint64_t c32 = (epos + 40 <= loader.elf.size())
                                                           ? (readU64(loader.elf, epos + 32) & 0xFFFFFFFFFFFFULL)
                                                           : 0ULL;
                                        uint64_t fva = 0;
                                        if (c40 != 0 && loader.findFuncStart(c40) != 0) fva = loader.findFuncStart(c40);
                                        else if (c32 != 0 && loader.findFuncStart(c32) != 0) fva = loader.findFuncStart(c32);
                                        if (fva != 0 && !vname.empty()) {
                                            loader.addr_by_name[vname] = fva;
                                            loader.vk_dispatch_entries.push_back({vname, fva});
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
                    if ((off == 0 || loader.elf[ro.addr + off - 1] == 0) &&
                        std::memcmp(&loader.elf[ro.addr + off], sym, slen + 1) == 0) {
                        str_va = ro.addr + off;
                        break;
                    }
                }
                if (str_va != 0) {
                    for (uint64_t pos = 0; pos + 48 <= relro.size; pos += 8) {
                        uint64_t val = readU64(loader.elf, relro.addr + pos) & 0xFFFFFFFFFFFFULL;
                        if (val == str_va) {
                            uint64_t cand40 = readU64(loader.elf, relro.addr + pos + 40) & 0xFFFFFFFFFFFFULL;
                            uint64_t cand32 = readU64(loader.elf, relro.addr + pos + 32) & 0xFFFFFFFFFFFFULL;
                            uint64_t fva = 0;
                            if (loader.findFuncStart(cand40) != 0) fva = loader.findFuncStart(cand40);
                            else if (loader.findFuncStart(cand32) != 0) fva = loader.findFuncStart(cand32);
                            if (fva != 0) {
                                loader.addr_by_name[sym] = fva;
                                break;
                            }
                        }
                    }
                }
            }
        }

        // 3. Discover mali_gpu_props_get and /dev/mali0 kbase JM & CSF UAPI wrapper functions
        if (loader.sections.count(".text")) {
            auto txt = loader.sections[".text"];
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
                uint32_t w = readU32(loader.elf, pc);
                if (w == 0x72A80201U) {
                    if (prev_hit != 0 && (pc - prev_hit) == 0x34 && !loader.addr_by_name.count("mali_gpu_props_get")) {
                        uint64_t fst = loader.findFuncStart(pc);
                        if (fst != 0) loader.addr_by_name["mali_gpu_props_get"] = fst;
                    }
                    prev_hit = pc;
                }
                // Check for single-instruction MOVZ W1, #0x8004 (KBASE_IOCTL_POST_TERM = 0x00008004)
                if (w == 0x52900081U && !loader.addr_by_name.count("kbase_post_term")) {
                    uint64_t fst = loader.findFuncStart(pc);
                    if (fst != 0 && loader.func_by_addr.count(fst) && loader.func_by_addr[fst].second <= 0x60) {
                        loader.addr_by_name["kbase_post_term"] = fst;
                    }
                }
                // Check for single-instruction MOVZ W1, #0x802c (KBASE_IOCTL_CS_EVENT_SIGNAL = 0x0000802c)
                if (w == 0x52900581U && !loader.addr_by_name.count("kbase_cs_event_signal")) {
                    uint64_t fst = loader.findFuncStart(pc);
                    if (fst != 0 && loader.func_by_addr.count(fst) && loader.func_by_addr[fst].second <= 0x80) {
                        loader.addr_by_name["kbase_cs_event_signal"] = fst;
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
                        if (w1_val == sig.first && !loader.addr_by_name.count(sig.second)) {
                            uint64_t fst = loader.findFuncStart(pc);
                            if (fst != 0) {
                                // For kbase_mem_free (0x40088007) and kbase_mem_query (0xc0188006),
                                // ensure we pick the standalone kbase wrapper (sz <= 0x100) rather than kbase_mem_alloc
                                if ((sig.first == 0x40088007U || sig.first == 0xc0108006U) &&
                                    loader.func_by_addr.count(fst) && loader.func_by_addr[fst].second > 0x100) {
                                    continue;
                                }
                                loader.addr_by_name[sig.second] = fst;
                            }
                        }
                    }
                }
            }
            // In JM drivers (r26p0, r49p1_v4), kbase_version_check_jm (0xc0048000) immediately precedes kbase_set_flags
            if (loader.addr_by_name.count("kbase_set_flags") && !loader.addr_by_name.count("kbase_version_check_csf")) {
                uint64_t sf = loader.addr_by_name["kbase_set_flags"];
                for (uint64_t back = 4; back <= 32 && sf >= back; back += 4) {
                    uint64_t prev_fn = loader.findFuncStart(sf - back);
                    if (prev_fn != 0 && prev_fn < sf && (sf - prev_fn) <= 0x80) {
                        loader.addr_by_name["kbase_version_check_jm"] = prev_fn;
                        break;
                    }
                }
            }
            // Auto-detect OSU_CONFIG_CPU_PAGE_SIZE_LOG2 global (.bss RVA) referenced inside kbase_cs_queue_bind or kbase_mem_alloc
            if (loader.addr_by_name.count("kbase_cs_queue_bind")) {
                uint64_t bstart = loader.addr_by_name["kbase_cs_queue_bind"];
                uint64_t bsz = loader.func_by_addr.count(bstart) ? loader.func_by_addr[bstart].second : 0x128;
                const auto &mc_dec = AArch64MCDecoder::instance();
                for (uint64_t pc = bstart; pc + 8 <= bstart + bsz; pc += 4) {
                    const auto d0 = mc_dec.decode(pc, readU32(loader.elf, pc));
                    const auto d1 = mc_dec.decode(pc + 4, readU32(loader.elf, pc + 4));
                    if (d0.kind == AArch64OpcodeKind::Adrp &&
                        d1.kind == AArch64OpcodeKind::AddSubImm && d1.is_64bit && !d1.is_sub && !d1.sets_flags) {
                        const unsigned rd0 = d0.operandRegIndex(0);
                        if (rd0 == d1.operandRegIndex(0) && rd0 == d1.operandRegIndex(1)) {
                            loader.kbase_page_shift_rva = d0.adrpTargetRva() + d1.addSubImmValue();
                            break;
                        }
                    }
                }
            }
            if (loader.kbase_page_shift_rva == 0 && loader.addr_by_name.count("kbase_mem_alloc")) {
                uint64_t mstart = loader.addr_by_name["kbase_mem_alloc"];
                uint64_t msz = loader.func_by_addr.count(mstart) ? loader.func_by_addr[mstart].second : 0x230;
                const auto &mc_dec = AArch64MCDecoder::instance();
                for (uint64_t pc = mstart; pc + 24 <= mstart + msz; pc += 4) {
                    const auto d0 = mc_dec.decode(pc, readU32(loader.elf, pc));
                    if (d0.kind == AArch64OpcodeKind::Adrp) {
                        const unsigned rd0 = d0.operandRegIndex(0);
                        const uint64_t page = d0.adrpTargetRva();
                        for (uint64_t p2 = pc + 4; p2 <= pc + 24 && p2 + 8 <= mstart + msz; p2 += 4) {
                            const auto d1 = mc_dec.decode(p2, readU32(loader.elf, p2));
                            if (d1.kind == AArch64OpcodeKind::LoadImmUnsigned && d1.mem_access_bytes == 8U &&
                                d1.operandRegIndex(1) == rd0 && d1.operandRegIndex(0) == rd0) {
                                const auto d2 = mc_dec.decode(p2 + 4, readU32(loader.elf, p2 + 4));
                                const auto d3 = mc_dec.decode(p2 + 8, readU32(loader.elf, p2 + 8));
                                auto is_ldr_w_self = [&](const DecodedAArch64Insn &di) {
                                    return di.kind == AArch64OpcodeKind::LoadImmUnsigned && di.mem_access_bytes == 4U &&
                                           !di.is_signed_load && di.operandRegIndex(0) == rd0 && di.operandRegIndex(1) == rd0;
                                };
                                if (is_ldr_w_self(d2) || is_ldr_w_self(d3)) {
                                    const uint64_t got_addr = page + d1.memImmOffsetBytes();
                                    if (got_addr + 8 <= loader.elf.size()) {
                                        loader.kbase_page_shift_rva = readU64(loader.elf, got_addr) & 0xFFFFFFFFFFFFULL;
                                        break;
                                    }
                                }
                            }
                        }
                        if (loader.kbase_page_shift_rva != 0) break;
                    }
                }
            }
        }

}

} // namespace mali_bionic
