#include "lifting/pic_jump_table.hpp"

#include <algorithm>
#include <set>
#include <tuple>

#include "lifting/aarch64_mc_decoder.hpp"

namespace mali_bionic {

namespace {

bool insnWritesGpr(uint32_t w, unsigned reg) {
    return AArch64MCDecoder::instance().decode(0, w).writesGpr(reg);
}

} // namespace

std::vector<uint64_t> detectPicJumpTable(
    const ELF64LoaderAndCallGraphPass &loader,
    uint64_t faddr,
    uint64_t end_addr,
    uint64_t pc,
    const std::vector<uint64_t> &sorted_leaders,
    const std::map<uint64_t, std::vector<uint64_t>> &preds) {
    std::vector<uint64_t> targets;
    if (pc < faddr + 20) return targets;

    const auto &mc_dec = AArch64MCDecoder::instance();
    const auto d_br = mc_dec.decode(pc, readU32(loader.elf, pc));
    if (d_br.kind != AArch64OpcodeKind::IndirectBranch) return targets;
    const unsigned br_reg = d_br.operandRegIndex(0);

    DecodedAArch64Insn d_ldrb{};
    DecodedAArch64Insn d_adr{};
    uint64_t ldrb_pc = 0;
    uint32_t elem_sz = 0;
    for (uint64_t back = 4; back <= 128 && pc >= faddr + back; back += 4) {
        const uint64_t cur_pc = pc - back;
        const auto d_cur = mc_dec.decode(cur_pc, readU32(loader.elf, cur_pc));
        if (!d_ldrb.valid && d_cur.kind == AArch64OpcodeKind::LoadRegOffset &&
            (d_cur.mem_access_bytes == 1U || d_cur.mem_access_bytes == 2U || d_cur.mem_access_bytes == 4U)) {
            d_ldrb = d_cur;
            ldrb_pc = cur_pc;
            elem_sz = d_cur.mem_access_bytes;
        } else if (!d_adr.valid && d_cur.kind == AArch64OpcodeKind::Adr && d_cur.operandRegIndex(0) == br_reg) {
            d_adr = d_cur;
        }
    }
    if (!d_ldrb.valid || !d_adr.valid || elem_sz == 0) return targets;

    const unsigned tbl_reg = d_ldrb.operandRegIndex(1);
    const unsigned idx_reg = d_ldrb.operandRegIndex(2);

    auto blockStartFor = [&](uint64_t addr) -> uint64_t {
        auto it = std::upper_bound(sorted_leaders.begin(), sorted_leaders.end(), addr);
        if (it == sorted_leaders.begin()) return faddr;
        return *(--it);
    };
    auto blockEndFor = [&](uint64_t bstart) -> uint64_t {
        auto it = std::upper_bound(sorted_leaders.begin(), sorted_leaders.end(), bstart);
        return (it == sorted_leaders.end()) ? end_addr : *it;
    };

    struct BaseSearchState {
        uint64_t blk_start;
        uint64_t scan_pc;
        unsigned cur_reg;
        uint32_t w_add;
    };
    uint64_t tbl_addr = 0;
    bool found_tbl = false;
    if (ldrb_pc > faddr) {
        std::vector<BaseSearchState> queue;
        std::set<std::tuple<uint64_t, unsigned, uint32_t>> visited;
        uint64_t start_blk = blockStartFor(ldrb_pc);
        queue.push_back({start_blk, ldrb_pc - 4, tbl_reg, 0});
        visited.insert({start_blk, tbl_reg, 0});

        for (size_t qi = 0; qi < queue.size() && qi < 2048; ++qi) {
            BaseSearchState st = queue[qi];
            bool clobbered = false;
            for (int64_t p = static_cast<int64_t>(st.scan_pc); p >= static_cast<int64_t>(st.blk_start); p -= 4) {
                uint64_t up = static_cast<uint64_t>(p);
                const uint32_t w = readU32(loader.elf, up);
                const auto d_up = mc_dec.decode(up, w);
                if (st.w_add == 0 && d_up.kind == AArch64OpcodeKind::AddSubImm &&
                    d_up.is_64bit && !d_up.is_sub && !d_up.sets_flags && d_up.operandRegIndex(0) == st.cur_reg) {
                    st.w_add = w;
                    st.cur_reg = d_up.operandRegIndex(1);
                    continue;
                }
                if (d_up.kind == AArch64OpcodeKind::Adrp && d_up.operandRegIndex(0) == st.cur_reg) {
                    const uint64_t page = d_up.adrpTargetRva();
                    uint64_t off12 = 0;
                    if (st.w_add != 0) {
                        off12 = mc_dec.decode(0, st.w_add).addSubImmValue();
                    }
                    tbl_addr = page + off12;
                    found_tbl = true;
                    break;
                }
                if (st.w_add == 0 && d_up.kind == AArch64OpcodeKind::Adr && d_up.rd == st.cur_reg) {
                    tbl_addr = d_up.adrTargetRva();
                    found_tbl = true;
                    break;
                }
                if (insnWritesGpr(w, st.cur_reg)) {
                    clobbered = true;
                    break;
                }
            }
            if (found_tbl) break;
            if (!clobbered) {
                auto pit = preds.find(st.blk_start);
                if (pit != preds.end()) {
                    for (uint64_t pblk : pit->second) {
                        uint64_t pend = blockEndFor(pblk);
                        if (pend <= pblk) continue;
                        auto key = std::make_tuple(pblk, st.cur_reg, st.w_add);
                        if (visited.insert(key).second) {
                            queue.push_back({pblk, pend - 4, st.cur_reg, st.w_add});
                        }
                    }
                }
            }
        }
    }
    if (!found_tbl && ldrb_pc > faddr) {
        // Linear intra-function fallback for loop-hoisted table base registers
        // whose predecessor chain crosses an earlier switch block.
        bool has_lin_add = false;
        uint64_t lin_add_off = 0;
        unsigned lin_reg = tbl_reg;
        for (int64_t p = static_cast<int64_t>(ldrb_pc) - 4; p >= static_cast<int64_t>(faddr); p -= 4) {
            const uint64_t up = static_cast<uint64_t>(p);
            const auto d_up = mc_dec.decode(up, readU32(loader.elf, up));
            if (!has_lin_add && d_up.kind == AArch64OpcodeKind::AddSubImm &&
                d_up.is_64bit && !d_up.is_sub && !d_up.sets_flags && d_up.rd == lin_reg) {
                has_lin_add = true;
                lin_add_off = d_up.addSubImmValue();
                lin_reg = d_up.rn;
                continue;
            }
            if (d_up.kind == AArch64OpcodeKind::Adrp && d_up.rd == lin_reg) {
                tbl_addr = d_up.adrpTargetRva() + (has_lin_add ? lin_add_off : 0ULL);
                found_tbl = true;
                break;
            }
            if (!has_lin_add && d_up.kind == AArch64OpcodeKind::Adr && d_up.rd == lin_reg) {
                tbl_addr = d_up.adrTargetRva();
                found_tbl = true;
                break;
            }
        }
    }
    if (!found_tbl) return targets;

    int max_idx = -1;
    unsigned cur_idx_reg = idx_reg;
    for (int64_t p = static_cast<int64_t>(ldrb_pc) - 4;
         p >= static_cast<int64_t>(faddr) && p >= static_cast<int64_t>(ldrb_pc) - 128;
         p -= 4) {
        const uint64_t up = static_cast<uint64_t>(p);
        const auto d_up = mc_dec.decode(up, readU32(loader.elf, up));
        // Match CMP W_idx/X_idx, #imm (SUBS WZR/XZR, Rn, #imm)
        if (d_up.kind == AArch64OpcodeKind::AddSubImm && d_up.is_sub && d_up.sets_flags &&
            d_up.rd == 31U && d_up.rn == cur_idx_reg) {
            max_idx = static_cast<int>(d_up.addSubImmValue());
            break;
        }
        // Match AND W_idx/X_idx, src, #mask (logical immediate with immr == 0 and imms < 8)
        if (d_up.kind == AArch64OpcodeKind::LogicalImm && d_up.sub_op == 0U &&
            d_up.rd == cur_idx_reg && d_up.bitfield_r == 0U && d_up.bitfield_s < 8U) {
            max_idx = (1 << (d_up.bitfield_s + 1U)) - 1;
            break;
        }
        // Follow register copy MOV Wd/Xd, Wm/Xm (ORR Wd/Xd, WZR/XZR, Wm/Xm) or ADD Wd/Xd, Wn/Xn, #0
        if (d_up.kind == AArch64OpcodeKind::LogicalShift && d_up.sub_op == 1U && !d_up.invert_rhs &&
            d_up.rn == 31U && d_up.shift_type == 0U && d_up.shift_amount == 0U && d_up.rd == cur_idx_reg) {
            cur_idx_reg = d_up.rm;
            continue;
        }
        if (d_up.kind == AArch64OpcodeKind::AddSubImm && !d_up.is_sub && !d_up.sets_flags &&
            d_up.addSubImmValue() == 0ULL && d_up.rd == cur_idx_reg) {
            cur_idx_reg = d_up.rn;
            continue;
        }
        if (d_up.writesGpr(cur_idx_reg)) {
            break;
        }
    }
    const uint64_t base_addr = d_adr.adrTargetRva();
    if (max_idx < 0) {
        // Bounds check was in an earlier BB or implicit via enum/struct field:
        // scan consecutive valid in-function entries in the .rodata jump table.
        // Sparse tables (e.g. MTK r44p1 sub_01cc9100: ~1066 entries with
        // default-entry runs up to 448 long between valid entries) must not
        // terminate the scan at a long default run -- default entries
        // (target == end_addr) are legitimate table slots. The table ends
        // at the first entry pointing outside the function (other than the
        // end_addr default), where adjacent .rodata/other tables begin.
        int scanned = -1;
        for (int idx = 0; idx < 8192; ++idx) {
            uint64_t eoff = tbl_addr + static_cast<uint64_t>(idx) * elem_sz;
            if (eoff + elem_sz > loader.elf.size()) break;
            int64_t sval = 0;
            if (elem_sz == 1) {
                sval = static_cast<int64_t>(loader.elf[eoff]);
            } else if (elem_sz == 2) {
                sval = static_cast<int64_t>(static_cast<uint16_t>(loader.elf[eoff]) |
                                            (static_cast<uint16_t>(loader.elf[eoff + 1]) << 8));
            } else {
                uint32_t v = readU32(loader.elf, eoff);
                sval = d_ldrb.is_signed_load ? static_cast<int64_t>(static_cast<int32_t>(v))
                                             : static_cast<int64_t>(v);
            }
            uint64_t t_rva = static_cast<uint64_t>(static_cast<int64_t>(base_addr) + (sval << 2));
            if (t_rva < faddr || t_rva > end_addr || (t_rva & 3ULL) != 0) break;
            if (t_rva == end_addr) continue;
            scanned = idx;
        }
        max_idx = scanned;
    }
    if (max_idx < 0 || max_idx > 8192) return targets;

    for (int idx = 0; idx <= max_idx; ++idx) {
        uint64_t eoff = tbl_addr + static_cast<uint64_t>(idx) * elem_sz;
        if (eoff + elem_sz > loader.elf.size()) break;
        int64_t sval = 0;
        if (elem_sz == 1) {
            sval = static_cast<int64_t>(loader.elf[eoff]);
        } else if (elem_sz == 2) {
            uint16_t h = static_cast<uint16_t>(loader.elf[eoff]) |
                         (static_cast<uint16_t>(loader.elf[eoff + 1]) << 8);
            sval = static_cast<int64_t>(h);
        } else {
            uint32_t v = readU32(loader.elf, eoff);
            sval = d_ldrb.is_signed_load
                 ? static_cast<int64_t>(static_cast<int32_t>(v))
                 : static_cast<int64_t>(v);
        }
        uint64_t t_rva = static_cast<uint64_t>(static_cast<int64_t>(base_addr) + (sval << 2));
        if (t_rva >= faddr && t_rva < end_addr) targets.push_back(t_rva);
    }
    return targets;
}

std::vector<JtVerifyFinding> verifyJumpTablesInFunction(
    const ELF64LoaderAndCallGraphPass &loader,
    uint64_t faddr) {
    std::vector<JtVerifyFinding> findings;
    uint64_t fsize = loader.getFuncExtent(faddr);
    if (fsize == 0) fsize = 4;
    uint64_t end_addr = faddr + fsize;
    std::set<uint64_t> leaders = {faddr};
    std::vector<uint64_t> br_pcs;
    const auto &mc_dec = AArch64MCDecoder::instance();
    for (uint64_t pc = faddr; pc < end_addr; pc += 4) {
        const auto d = mc_dec.decode(pc, readU32(loader.elf, pc));
        if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
            if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
            if (pc + 4 < end_addr) leaders.insert(pc + 4);
        } else if (d.is_conditional_branch && d.has_branch_target) {
            if (d.branch_target >= faddr && d.branch_target < end_addr) leaders.insert(d.branch_target);
            if (pc + 4 < end_addr) leaders.insert(pc + 4);
        } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
            if (d.kind == AArch64OpcodeKind::IndirectBranch) br_pcs.push_back(pc);
            if (pc + 4 < end_addr) leaders.insert(pc + 4);
        }
    }
    if (br_pcs.empty()) return findings;
    std::vector<uint64_t> cfg_leaders(leaders.begin(), leaders.end());
    std::map<uint64_t, std::vector<uint64_t>> preds;
    for (size_t i = 0; i < cfg_leaders.size(); ++i) {
        uint64_t bstart = cfg_leaders[i];
        uint64_t bend = (i + 1 < cfg_leaders.size()) ? cfg_leaders[i + 1] : end_addr;
        if (bend <= bstart) continue;
        uint64_t last_pc = bend - 4;
        const auto d = mc_dec.decode(last_pc, readU32(loader.elf, last_pc));
        bool falls_through = true;
        if (d.kind == AArch64OpcodeKind::BranchUncond && d.has_branch_target) {
            if (d.branch_target >= faddr && d.branch_target < end_addr) preds[d.branch_target].push_back(bstart);
            falls_through = false;
        } else if (d.is_conditional_branch && d.has_branch_target) {
            if (d.branch_target >= faddr && d.branch_target < end_addr) preds[d.branch_target].push_back(bstart);
        } else if (d.kind == AArch64OpcodeKind::IndirectBranch || d.kind == AArch64OpcodeKind::Return) {
            falls_through = false;
        }
        if (falls_through && bend < end_addr) preds[bend].push_back(bstart);
    }
    for (uint64_t pc : br_pcs) {
        JtVerifyFinding f;
        f.fn_rva = faddr;
        f.br_rva = pc;
        auto jt = detectPicJumpTable(loader, faddr, end_addr, pc, cfg_leaders, preds);
        if (!jt.empty()) {
            f.resolved = true;
            f.looks_like_pic_jt = true;
            f.target_count = jt.size();
        } else {
            const unsigned br_reg = mc_dec.decode(pc, readU32(loader.elf, pc)).rn;
            bool saw_ldr = false, saw_adr = false;
            for (uint64_t back = 4; back <= 128 && pc >= faddr + back; back += 4) {
                const auto d_back = mc_dec.decode(pc - back, readU32(loader.elf, pc - back));
                if (d_back.kind == AArch64OpcodeKind::LoadRegOffset &&
                    (d_back.mem_access_bytes == 1U || d_back.mem_access_bytes == 2U || d_back.mem_access_bytes == 4U)) {
                    saw_ldr = true;
                }
                if (d_back.kind == AArch64OpcodeKind::Adr && d_back.rd == br_reg) saw_adr = true;
            }
            f.looks_like_pic_jt = (saw_ldr && saw_adr);
        }
        findings.push_back(f);
    }
    return findings;
}

} // namespace mali_bionic
