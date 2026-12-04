#pragma once

#include <cstdint>
#include <string>

#include "mali_kbase_plugins/elf_ko_loader.hpp"

namespace mali_bionic::ko_lifter {

using KoRelaEntry = mali_bionic::KoRelaEntry;
using KoSymbolInfo = mali_bionic::KoSymbolInfo;
using RodataTableDesc = mali_bionic::KoRodataTableDesc;
using ParsedKoModule = mali_bionic::ELF64KoLoaderPass;

/// Parses an ELF64 ET_REL `.ko` module via `ELF64KoLoaderPass`.
bool parse_elf64_ko(const std::string &label, const std::string &path,
                    ParsedKoModule &out_mod, std::string &err);

/// Infers the `.rodata` slice size at `off_ro` from symbol/relocation boundaries.
uint32_t infer_rodata_slice_size(const ParsedKoModule &m, uint64_t off_ro);

/// Lifts the primary r44p1 and husky_r54p1 `.ko` modules (plus any discovered
/// `kernel/*.ko` variants) through the unified `AArch64ToLLVMIRLiftingPass`
/// into `lifted_kbase_ko.h`, `lifted_kbase_ko.c`, `lifted_kbase_ko.ll`, and
/// native PIC object files.
bool lift_ko_modules_to_c_and_ir(
    const std::string &r44_ko_path,
    const std::string &husky_ko_path,
    const std::string &out_hdr_path,
    const std::string &out_c_path,
    const std::string &out_ll_path,
    std::string &err,
    const std::string &out_obj_x86_path = "",
    const std::string &out_obj_arm64_path = "",
    bool full_indirect_dispatch = false,
    bool count_insns = true,
    bool instrument_calls = true);

/// Lifts a single `.ko` module through the unified `AArch64ToLLVMIRLiftingPass`
/// into LLVM IR and an optional native x86-64 PIC object file.
bool lift_single_ko_module_to_ir(
    const std::string &ko_path,
    const std::string &label,
    const std::string &out_ll_path,
    std::string &err,
    const std::string &out_obj_path = "",
    bool full_indirect_dispatch = false,
    bool count_insns = true,
    bool instrument_calls = true);

} // namespace mali_bionic::ko_lifter
