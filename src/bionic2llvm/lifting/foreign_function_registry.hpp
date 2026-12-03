#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>

#include "lifting/lifter_config.hpp"

namespace mali_bionic {

/// Classifies how an external/foreign function call should be lowered in IR.
enum class ForeignCallKind : uint8_t {
    None = 0,
    /// Userspace Bionic PLT call lowered inline via `@llvm.mali.bionic.plt64.<sym>`.
    BionicHotInlinePlt,
    /// Userspace Bionic PLT call dispatched through `@<plt_table>[table_index]`.
    BionicIndexedPlt,
    /// Direct call to another lifted function in the same module (e.g. `@lifted_<label>_<fn>`).
    DirectLiftedCallee,
    /// Linux kernel external symbol dispatched via `@lifted_kernel_shim_dispatch_id`.
    KernelShimId,
};

/// Resolved target metadata for a registered PLT stub or foreign kernel symbol.
struct ForeignCallTarget {
    ForeignCallKind kind = ForeignCallKind::None;
    std::string symbol_name;
    std::string ir_symbol;
    size_t table_index = 0;
    uint32_t shim_id = 0;

    bool valid() const { return kind != ForeignCallKind::None; }
};

/// Unified registry mapping call targets (by PLT RVA for ET_DYN `.so` modules,
/// or by symbol name for ET_REL `.ko` modules) to their lowering strategy.
class ForeignFunctionRegistry {
public:
    /// Registers a userspace Bionic PLT stub at `plt_rva`.
    void registerBionicPlt(uint64_t plt_rva, std::string sym, size_t table_idx, bool has_table_idx) {
        ForeignCallTarget entry;
        entry.symbol_name = std::move(sym);
        if (!isHotInlinePltSym(entry.symbol_name) && has_table_idx) {
            entry.kind = ForeignCallKind::BionicIndexedPlt;
            entry.table_index = table_idx;
        } else {
            entry.kind = ForeignCallKind::BionicHotInlinePlt;
            entry.ir_symbol = "llvm.mali.bionic.plt64." + entry.symbol_name;
        }
        by_rva_[plt_rva] = std::move(entry);
    }

    /// Registers a direct lifted callee symbol (e.g. an intra-.ko target function).
    void registerDirectCallee(std::string sym, std::string ir_sym) {
        ForeignCallTarget entry;
        entry.kind = ForeignCallKind::DirectLiftedCallee;
        entry.symbol_name = sym;
        entry.ir_symbol = std::move(ir_sym);
        by_name_[std::move(sym)] = std::move(entry);
    }

    /// Registers an exact foreign kernel symbol mapped to a `LiftedKernelShimId`.
    void registerKernelShim(std::string sym, uint32_t shim_id) {
        ForeignCallTarget entry;
        entry.kind = ForeignCallKind::KernelShimId;
        entry.symbol_name = sym;
        entry.shim_id = shim_id;
        by_name_[std::move(sym)] = std::move(entry);
    }

    /// Registers a prefix-matched foreign kernel symbol (e.g. `_copy_from_user*`).
    void registerKernelShimPrefix(std::string prefix, uint32_t shim_id) {
        prefix_shims_.emplace_back(std::move(prefix), shim_id);
    }

    /// Sets the fallback `LiftedKernelShimId` for unregistered external kernel calls.
    void setDefaultKernelShim(uint32_t shim_id) {
        has_default_kernel_shim_ = true;
        default_kernel_shim_id_ = shim_id;
    }

    /// Looks up a registered target by guest RVA (used in `.so` PLT mode).
    const ForeignCallTarget *lookupByRva(uint64_t rva) const {
        auto it = by_rva_.find(rva);
        return (it != by_rva_.end()) ? &it->second : nullptr;
    }

    /// Looks up a registered target by symbol name (used in `.ko` mode).
    /// Checks exact matches first, then prefix matches, then the default kernel shim.
    ForeignCallTarget lookupByName(const std::string &sym) const {
        auto it = by_name_.find(sym);
        if (it != by_name_.end()) {
            return it->second;
        }
        for (const auto &kv : prefix_shims_) {
            if (sym.rfind(kv.first, 0) == 0) {
                ForeignCallTarget entry;
                entry.kind = ForeignCallKind::KernelShimId;
                entry.symbol_name = sym;
                entry.shim_id = kv.second;
                return entry;
            }
        }
        if (has_default_kernel_shim_) {
            ForeignCallTarget entry;
            entry.kind = ForeignCallKind::KernelShimId;
            entry.symbol_name = sym;
            entry.shim_id = default_kernel_shim_id_;
            return entry;
        }
        return ForeignCallTarget{};
    }

    bool hasRva(uint64_t rva) const { return by_rva_.count(rva) != 0; }
    bool empty() const { return by_rva_.empty() && by_name_.empty() && !has_default_kernel_shim_; }

    /// Registers an explicit host-symbol bridge for a PLT stub at `plt_rva`.
    void registerDirectHostPlt(uint64_t plt_rva, std::string guest_sym, std::string host_sym) {
        ForeignCallTarget entry;
        entry.kind = ForeignCallKind::BionicHotInlinePlt;
        entry.symbol_name = std::move(guest_sym);
        entry.ir_symbol = "llvm.bionic2llvm.direct_host." + host_sym;
        by_rva_[plt_rva] = std::move(entry);
    }

    /// Builds a userspace Bionic `.so` PLT registry from `closure_plts`,
    /// `plt_index_map`, and optional plugin-supplied `plt_overrides`.
    static ForeignFunctionRegistry forBionicSo(
        const std::map<uint64_t, std::string> &closure_plts,
        const std::map<std::string, size_t> &plt_index_map,
        const std::map<std::string, std::string> *plt_overrides = nullptr) {
        ForeignFunctionRegistry reg;
        for (const auto &kv : closure_plts) {
            if (plt_overrides) {
                auto ov = plt_overrides->find(kv.second);
                if (ov != plt_overrides->end()) {
                    reg.registerDirectHostPlt(kv.first, kv.second, ov->second);
                    continue;
                }
            }
            auto idx_it = plt_index_map.find(kv.second);
            reg.registerBionicPlt(kv.first, kv.second,
                                  (idx_it != plt_index_map.end()) ? idx_it->second : 0,
                                  idx_it != plt_index_map.end());
        }
        return reg;
    }

private:
    std::unordered_map<uint64_t, ForeignCallTarget> by_rva_;
    std::unordered_map<std::string, ForeignCallTarget> by_name_;
    std::vector<std::pair<std::string, uint32_t>> prefix_shims_;
    bool has_default_kernel_shim_ = false;
    uint32_t default_kernel_shim_id_ = 0;
};

} // namespace mali_bionic
