#pragma once

#include <cstddef>
#include <cstdint>
#include "guest_memory_map.h"
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "lifter_config.hpp"
#include "ir/lifted_ir.hpp"

namespace mali_bionic {

/// Loads a 64-bit AArch64 Android Bionic ELF shared object, maps PT_LOAD segments,
/// applies RELR/APS2/RELA relocations, parses .eh_frame/.dynsym/.plt, discovers
/// Vulkan/kbase/CMPBE entrypoints, and computes the transitive call-graph closure
/// using LLVM's AArch64 MCDisassembler frontend.
class AArch64LifterPlugin;

class ELF64LoaderAndCallGraphPass {
public:
    struct GlobDatReloc {
        uint64_t r_offset;
        uint32_t r_type;
        std::string sym_name;
    };

    std::vector<uint8_t> raw;
    std::vector<uint8_t> elf;
    std::string driver_version = "unknown-64bit";
    std::string build_id_short = "";
    std::vector<std::pair<uint64_t, uint64_t>> text_ranges;
    std::map<std::string, SectionInfo> sections;
    std::map<uint64_t, std::pair<std::string, uint64_t>> func_by_addr;
    std::map<std::string, uint64_t> addr_by_name;
    std::vector<DynSymEntry> dynsyms;
    std::map<uint64_t, std::string> plt_map;
    std::vector<uint64_t> sorted_fstarts;
    std::set<uint64_t> relocated_data_slots;
    std::vector<uint64_t> closure_funcs;
    std::unordered_set<uint64_t> leaf_safe_funcs;
    std::map<uint64_t, std::string> closure_plts;
    uint64_t ctx_malloc_offset = 0x78;
    uint64_t hmi_rva = 0;
    uint64_t kbase_page_shift_rva = 0;
    uint64_t vk_dispatch_table_rva = 0;
    uint64_t vk_dispatch_table_count = 0;
    uint64_t vk_dispatch_table_stride = 0;
    std::vector<std::pair<std::string, uint64_t>> vk_dispatch_entries;
    std::vector<uint64_t> init_array_funcs;
    std::vector<GlobDatReloc> glob_dat_relocs;
    std::vector<std::pair<std::string, uint64_t>> exported_funcs;
    std::vector<std::pair<std::string, uint64_t>> exported_data;
    uint64_t image_base = mali_bionic::mem::kGuestDriverBase;
    const AArch64LifterPlugin* domain_plugin = nullptr;
    bool seed_all_dynsyms = false;
    std::string closure_mode = "minimal";
    int closure_depth = 2;
    std::string seed_file = "";
    std::string bootstrap_seeds_file = "";
    bool include_dispatch_table_roots = true;
    std::vector<std::string> extra_seed_symbols;
    std::string ctx_malloc_probe_symbol;
    size_t seed_file_loaded_count = 0;
    size_t core_seed_count = 0;
    std::string so_path_loaded;
    std::unordered_map<uint64_t, mali_bionic::lifter::Module::DebugLocInfo> dwarf_lines;
    bool has_dwarf_lines = false;

    /// Loads the ELF file, maps segments, applies relocations, and parses .eh_frame/.dynsym/.plt
    /// without computing the call-graph closure (used by JIT sessions).
    bool loadAndPrepareOnly(const std::string &so_path,
                            uint64_t img_base = mali_bionic::mem::kGuestDriverBase,
                            bool seed_all = false);

    /// Runs the full ELF load, entrypoint discovery, call-graph closure, DWARF line load,
    /// and ctx->malloc offset detection pipeline.
    bool run(const std::string &so_path,
             uint64_t img_base = mali_bionic::mem::kGuestDriverBase,
             bool seed_all = false);

    bool isExecutableRva(uint64_t addr) const;
    uint64_t findFuncStart(uint64_t addr) const;
    uint64_t getFuncExtent(uint64_t faddr) const;

private:
    bool isExecAddr(uint64_t addr) const;
    void parseEhFrame();
    void parseDynsym();
    void applyRelocations();
    void parsePlt();
    void computeClosure();
    void computeLeafSafeFunctions();
    void loadDwarfDebugLines();
    void detectCtxMallocOffset();
};

} // namespace mali_bionic
