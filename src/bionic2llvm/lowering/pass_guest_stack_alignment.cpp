// bionic2llvm Pass Implementation: Pass 11 - GuestStackAndAlignmentPass
// Operates natively on llvm::Function / llvm::BasicBlock / llvm::Instruction.
#include "lowering/passes.hpp"

#include <algorithm>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Alignment.h"

namespace mali_bionic::lifter {

namespace {

int constAlign(uint64_t v) {
    if (v == 0) return 16;
    uint64_t lsb = v & (~v + 1ULL);
    return static_cast<int>(std::min<uint64_t>(16, lsb));
}

// Extracts AArch64 GPR index (0..31) if `ptr` is `getelementptr i8, ptr %c, i64 offset`.
int extractCpuGprIndex(const llvm::Value* ptr, const llvm::Value* cpu_arg) {
    const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr);
    if (!gep || gep->getPointerOperand() != cpu_arg || gep->getNumIndices() != 1) return -1;
    const auto* ci = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (!ci) return -1;
    const int64_t off = ci->getSExtValue();
    if (off >= 0 && off < 31 * 8 && (off % 8) == 0) return static_cast<int>(off / 8);
    if (off == 256) return 31; // SP
    return -1;
}

bool runOnModule(Module& M, bool enabled) {
    if (!enabled) return false;
    bool changed = false;
    for (auto& fn : M.functions) {
        if (!fn->hle_symbol.empty() || !fn->llvm_fn || fn->llvm_fn->isDeclaration()) continue;
        llvm::Function& lf = *fn->llvm_fn;
        if (lf.empty() || lf.arg_empty()) continue;
        const llvm::Value* cpu_arg = lf.getArg(0);

        std::vector<llvm::BasicBlock*> bbs;
        std::unordered_map<llvm::BasicBlock*, size_t> bb_idx;
        for (llvm::BasicBlock& bb : lf) {
            bb_idx[&bb] = bbs.size();
            bbs.push_back(&bb);
        }
        const size_t n_blocks = bbs.size();
        std::vector<bool> visited(n_blocks, false);
        std::vector<std::unordered_map<int, int>> in_align(n_blocks), out_align(n_blocks);
        std::vector<std::unordered_set<int>> in_stack(n_blocks), out_stack(n_blocks);
        in_align[0][31] = 16;
        in_stack[0].insert(31);

        auto simulate = [&](size_t bi,
                            const std::unordered_map<int, int>& start_align,
                            const std::unordered_set<int>& start_stack,
                            std::unordered_map<int, int>& end_align,
                            std::unordered_set<int>& end_stack,
                            bool rewrite) {
            end_align = start_align;
            end_stack = start_stack;
            end_align[31] = 16;
            end_stack.insert(31);

            std::unordered_map<const llvm::Value*, int> val_align;
            std::unordered_set<const llvm::Value*> val_stack;

            auto getAlign = [&](const llvm::Value* v) -> int {
                if (const auto* ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
                    if (ci->getBitWidth() <= 64) return constAlign(ci->getZExtValue());
                }
                auto it = val_align.find(v);
                return (it != val_align.end()) ? it->second : 1;
            };

            for (llvm::Instruction& inst : *bbs[bi]) {
                if (llvm::isa<llvm::CallBase>(&inst)) {
                    for (auto it = end_align.begin(); it != end_align.end(); ) {
                        int r = it->first;
                        if ((r >= 19 && r <= 29) || r == 31) ++it;
                        else it = end_align.erase(it);
                    }
                    for (auto it = end_stack.begin(); it != end_stack.end(); ) {
                        int r = *it;
                        if ((r >= 19 && r <= 29) || r == 31) ++it;
                        else it = end_stack.erase(it);
                    }
                    end_align[31] = 16;
                    end_stack.insert(31);
                    continue;
                }
                if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
                    int gpr = extractCpuGprIndex(ld->getPointerOperand(), cpu_arg);
                    if (gpr >= 0) {
                        auto it = end_align.find(gpr);
                        if (it != end_align.end()) val_align[ld] = it->second;
                        if (end_stack.count(gpr)) val_stack.insert(ld);
                        continue;
                    }
                    if (rewrite) {
                        if (const auto* i2p = llvm::dyn_cast<llvm::IntToPtrInst>(ld->getPointerOperand())) {
                            const llvm::Value* addr = i2p->getOperand(0);
                            unsigned sz = static_cast<unsigned>(M.raw_module().getDataLayout().getTypeStoreSize(ld->getType()));
                            int nat = (sz <= 1) ? 1 : (sz <= 2) ? 2 : (sz <= 4) ? 4 : (sz <= 8) ? 8 : 16;
                            int proven = std::min(nat, getAlign(addr));
                            if (proven > static_cast<int>(ld->getAlign().value())) {
                                ld->setAlignment(llvm::Align(static_cast<uint64_t>(proven)));
                                changed = true;
                            }
                            if (val_stack.count(addr) && n_blocks <= 32) {
                                M.attach_stack_alias_md(ld);
                                changed = true;
                            }
                        }
                    }
                    continue;
                }
                if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                    int gpr = extractCpuGprIndex(st->getPointerOperand(), cpu_arg);
                    if (gpr >= 0) {
                        const llvm::Value* sv = st->getValueOperand();
                        int a = getAlign(sv);
                        if (gpr == 31) a = std::max(a, 16);
                        end_align[gpr] = a;
                        if (val_stack.count(sv) || gpr == 31) end_stack.insert(gpr);
                        else end_stack.erase(gpr);
                        continue;
                    }
                    if (rewrite) {
                        if (const auto* i2p = llvm::dyn_cast<llvm::IntToPtrInst>(st->getPointerOperand())) {
                            const llvm::Value* addr = i2p->getOperand(0);
                            unsigned sz = static_cast<unsigned>(M.raw_module().getDataLayout().getTypeStoreSize(st->getValueOperand()->getType()));
                            int nat = (sz <= 1) ? 1 : (sz <= 2) ? 2 : (sz <= 4) ? 4 : (sz <= 8) ? 8 : 16;
                            int proven = std::min(nat, getAlign(addr));
                            if (proven > static_cast<int>(st->getAlign().value())) {
                                st->setAlignment(llvm::Align(static_cast<uint64_t>(proven)));
                                changed = true;
                            }
                            if (val_stack.count(addr) && n_blocks <= 32) {
                                M.attach_stack_alias_md(st);
                                changed = true;
                            }
                        }
                    }
                    continue;
                }
                if (auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
                    auto opc = bo->getOpcode();
                    if (opc == llvm::Instruction::Add || opc == llvm::Instruction::Sub || opc == llvm::Instruction::Or) {
                        val_align[bo] = std::gcd(getAlign(bo->getOperand(0)), getAlign(bo->getOperand(1)));
                        if (val_stack.count(bo->getOperand(0)) || val_stack.count(bo->getOperand(1))) {
                            val_stack.insert(bo);
                        }
                    } else if (opc == llvm::Instruction::Shl) {
                        if (const auto* ci = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
                            uint64_t sh = ci->getZExtValue();
                            if (sh < 64) {
                                val_align[bo] = std::min(16, getAlign(bo->getOperand(0)) * constAlign(1ULL << sh));
                            }
                        }
                    }
                }
            }
        };

        bool df_changed = true;
        int iter = 0;
        while (df_changed && iter++ < 16) {
            df_changed = false;
            for (size_t bi = 0; bi < n_blocks; ++bi) {
                std::unordered_map<int, int> merged_align;
                std::unordered_set<int> merged_stack;
                if (bi == 0) {
                    merged_align[31] = 16;
                    merged_stack.insert(31);
                } else {
                    bool first_pred = true;
                    for (llvm::BasicBlock* pred_bb : llvm::predecessors(bbs[bi])) {
                        auto pit = bb_idx.find(pred_bb);
                        if (pit == bb_idx.end() || !visited[pit->second]) continue;
                        size_t p = pit->second;
                        if (first_pred) {
                            merged_align = out_align[p];
                            merged_stack = out_stack[p];
                            first_pred = false;
                        } else {
                            for (auto it = merged_align.begin(); it != merged_align.end(); ) {
                                auto oit = out_align[p].find(it->first);
                                if (oit == out_align[p].end()) {
                                    it = merged_align.erase(it);
                                } else {
                                    it->second = std::gcd(it->second, oit->second);
                                    if (it->second <= 1) it = merged_align.erase(it);
                                    else ++it;
                                }
                            }
                            for (auto it = merged_stack.begin(); it != merged_stack.end(); ) {
                                if (!out_stack[p].count(*it)) it = merged_stack.erase(it);
                                else ++it;
                            }
                        }
                    }
                    if (first_pred) {
                        merged_align[31] = 16;
                        merged_stack.insert(31);
                    }
                }

                std::unordered_map<int, int> new_out_align;
                std::unordered_set<int> new_out_stack;
                simulate(bi, merged_align, merged_stack, new_out_align, new_out_stack, false);

                if (!visited[bi] || in_align[bi] != merged_align || in_stack[bi] != merged_stack ||
                    out_align[bi] != new_out_align || out_stack[bi] != new_out_stack) {
                    visited[bi] = true;
                    in_align[bi] = std::move(merged_align);
                    in_stack[bi] = std::move(merged_stack);
                    out_align[bi] = std::move(new_out_align);
                    out_stack[bi] = std::move(new_out_stack);
                    df_changed = true;
                }
            }
        }

        for (size_t bi = 0; bi < n_blocks; ++bi) {
            std::unordered_map<int, int> dummy_align;
            std::unordered_set<int> dummy_stack;
            simulate(bi, in_align[bi], in_stack[bi], dummy_align, dummy_stack, true);
        }
    }
    return changed;
}

} // namespace

bool GuestStackAndAlignmentPass::run(Module& M) {
    return runOnModule(M, enabled_);
}

} // namespace mali_bionic::lifter
