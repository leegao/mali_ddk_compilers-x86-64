#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

#include "../../mali_kbase_abi/aot_cpu_state.h"

namespace mali_bionic {

/// Thin, typed helper over native `llvm::IRBuilder<>` for AArch64 lifting and
/// lowering passes. Derives all `AOTCPUState` field offsets directly from
/// `offsetof(AOTCPUState, ...)` on opaque pointers (`ptr`), eliminating manual
/// struct-type mirroring, and optionally manages `llvm::DIBuilder` line metadata.
class LifterIRHelper {
public:
    LifterIRHelper(llvm::IRBuilder<> &irb, llvm::Module &mod)
        : irb_(irb), mod_(mod), ctx_(mod.getContext()) {}

    llvm::IRBuilder<> &builder() { return irb_; }
    llvm::Module &module() { return mod_; }
    llvm::LLVMContext &context() { return ctx_; }

    llvm::Type *i8Ty() const { return llvm::Type::getInt8Ty(ctx_); }
    llvm::Type *i32Ty() const { return llvm::Type::getInt32Ty(ctx_); }
    llvm::Type *i64Ty() const { return llvm::Type::getInt64Ty(ctx_); }
    llvm::Type *i128Ty() const { return llvm::Type::getInt128Ty(ctx_); }
    llvm::Type *ptrTy() const { return llvm::PointerType::get(ctx_, 0); }

    /// Returns a byte-offset `inbounds` GEP into `AOTCPUState` at `byte_off`.
    llvm::Value *gepCpuField(llvm::Value *cpu_ptr, size_t byte_off, const llvm::Twine &name = "") {
        return irb_.CreateConstInBoundsGEP1_64(i8Ty(), cpu_ptr, static_cast<uint64_t>(byte_off), name);
    }

    llvm::Value *loadX(llvm::Value *cpu_ptr, unsigned reg_idx, const llvm::Twine &name = "") {
        const size_t off = offsetof(AOTCPUState, x) + static_cast<size_t>(reg_idx) * sizeof(uint64_t);
        return irb_.CreateAlignedLoad(i64Ty(), gepCpuField(cpu_ptr, off), llvm::Align(8), name);
    }

    void storeX(llvm::Value *cpu_ptr, unsigned reg_idx, llvm::Value *val) {
        const size_t off = offsetof(AOTCPUState, x) + static_cast<size_t>(reg_idx) * sizeof(uint64_t);
        irb_.CreateAlignedStore(val, gepCpuField(cpu_ptr, off), llvm::Align(8));
    }

    llvm::Value *loadSp(llvm::Value *cpu_ptr, const llvm::Twine &name = "sp") {
        return irb_.CreateAlignedLoad(i64Ty(), gepCpuField(cpu_ptr, offsetof(AOTCPUState, sp)), llvm::Align(8), name);
    }

    void storeSp(llvm::Value *cpu_ptr, llvm::Value *val) {
        irb_.CreateAlignedStore(val, gepCpuField(cpu_ptr, offsetof(AOTCPUState, sp)), llvm::Align(8));
    }

    llvm::Value *loadPc(llvm::Value *cpu_ptr, const llvm::Twine &name = "pc") {
        return irb_.CreateAlignedLoad(i64Ty(), gepCpuField(cpu_ptr, offsetof(AOTCPUState, pc)), llvm::Align(8), name);
    }

    void storePc(llvm::Value *cpu_ptr, llvm::Value *val) {
        irb_.CreateAlignedStore(val, gepCpuField(cpu_ptr, offsetof(AOTCPUState, pc)), llvm::Align(8));
    }

    llvm::Value *loadV(llvm::Value *cpu_ptr, unsigned vec_idx, const llvm::Twine &name = "") {
        const size_t off = offsetof(AOTCPUState, v) + static_cast<size_t>(vec_idx) * sizeof(__uint128_t);
        return irb_.CreateAlignedLoad(i128Ty(), gepCpuField(cpu_ptr, off), llvm::Align(16), name);
    }

    void storeV(llvm::Value *cpu_ptr, unsigned vec_idx, llvm::Value *val) {
        const size_t off = offsetof(AOTCPUState, v) + static_cast<size_t>(vec_idx) * sizeof(__uint128_t);
        irb_.CreateAlignedStore(val, gepCpuField(cpu_ptr, off), llvm::Align(16));
    }

    /// Initializes a `DICompileUnit` for native `DIBuilder` line-table emission.
    void beginDebugCompileUnit(llvm::StringRef default_file, llvm::StringRef directory = "") {
        if (dib_) return;
        mod_.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
        mod_.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
        dib_ = std::make_unique<llvm::DIBuilder>(mod_);
        cu_file_ = dib_->createFile(default_file, directory);
        dib_->createCompileUnit(
            llvm::dwarf::DW_LANG_C, cu_file_, "bionic2llvm",
            /*isOptimized=*/true, /*Flags=*/"", /*RV=*/0,
            /*SplitName=*/"", llvm::DICompileUnit::LineTablesOnly);
    }

    llvm::DISubprogram *createDebugSubprogram(llvm::Function *fn, llvm::StringRef file, uint32_t line) {
        if (!dib_ || !fn) return nullptr;
        llvm::DIFile *dif = getOrCreateFile(file);
        auto *subr_ty = dib_->createSubroutineType(dib_->getOrCreateTypeArray({}));
        auto *sp = dib_->createFunction(
            dif, fn->getName(), fn->getName(), dif, line, subr_ty, line,
            llvm::DINode::FlagPrototyped,
            llvm::DISubprogram::SPFlagDefinition | llvm::DISubprogram::SPFlagOptimized);
        fn->setSubprogram(sp);
        return sp;
    }

    void setDebugLocation(llvm::DISubprogram *sp, uint32_t line, uint32_t col = 0) {
        if (!sp) return;
        irb_.SetCurrentDebugLocation(llvm::DILocation::get(ctx_, line, col, sp));
    }

    void finalizeDebugInfo() {
        if (dib_) {
            dib_->finalize();
        }
    }

private:
    llvm::DIFile *getOrCreateFile(llvm::StringRef file) {
        std::string key(file);
        auto it = di_files_.find(key);
        if (it != di_files_.end()) return it->second;
        llvm::DIFile *f = dib_->createFile(file, "");
        di_files_[key] = f;
        return f;
    }

    llvm::IRBuilder<> &irb_;
    llvm::Module &mod_;
    llvm::LLVMContext &ctx_;
    std::unique_ptr<llvm::DIBuilder> dib_;
    llvm::DIFile *cu_file_ = nullptr;
    std::unordered_map<std::string, llvm::DIFile *> di_files_;
};

} // namespace mali_bionic
