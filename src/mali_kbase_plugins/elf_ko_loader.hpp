#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "lifting/aarch64_mc_decoder.hpp"
#include "lifting/guest_image_view.hpp"

namespace mali_bionic {

/// Single ELF64 `.rela.text` relocation entry in a relocatable `.ko` module.
struct KoRelaEntry {
    uint32_t r_type = 0;
    std::string sym_name;
    uint16_t sym_shndx = 0;
    uint64_t sym_val = 0;
    int64_t r_addend = 0;
};

/// Symbol metadata extracted from a `.ko` module's `.symtab`.
struct KoSymbolInfo {
    uint8_t st_info = 0;
    uint16_t st_shndx = 0;
    uint64_t st_value = 0;
    uint64_t st_size = 0;
};

/// Discovered `.rodata` slice referenced by `ADRP` relocations in target functions.
struct KoRodataTableDesc {
    std::string fallback_symbol;
    uint32_t offset = 0;
    uint32_t size = 0;
};

/// Loads a relocatable AArch64 Linux kernel module (ELF64 `ET_REL` `.ko`),
/// resolves `.rela.text` relocations, infers `.rodata` slice boundaries,
/// discovers referenced `.rodata` tables, and recovers 32-bit PIC jump tables
/// using `AArch64MCDecoder` (zero text disassembly).
///
/// Serves as the `.ko` analogue of `ELF64LoaderAndCallGraphPass` and implements
/// `AArch64GuestImageView` so `AArch64ToLLVMIRLiftingPass` can lift kernel
/// functions directly.
class ELF64KoLoaderPass : public AArch64GuestImageView {
public:
    std::string label;
    std::string path;
    uint32_t profile_id = 0;
    std::vector<uint8_t> text;
    std::vector<uint8_t> rodata;
    uint16_t text_idx = 0;
    uint16_t ro_idx = 0;
    std::map<std::string, KoSymbolInfo> sym_by_name;
    std::map<uint64_t, std::string> sym_by_addr;
    std::map<uint64_t, std::string> ro_sym_by_addr;
    std::vector<uint64_t> ro_boundaries;
    std::map<uint64_t, KoRodataTableDesc> ro_tables;
    std::map<uint64_t, KoRelaEntry> relas;

    /// Parses an ELF64 `ET_REL` `.ko` binary at `ko_path` under profile `mod_label`.
    bool parse(const std::string &mod_label, const std::string &ko_path, std::string &err);

    /// Infers the byte length of the `.rodata` slice starting at `off_ro` using
    /// `.symtab` and `.rela.text` boundary markers.
    uint32_t inferRodataSliceSize(uint64_t off_ro) const;

    /// Scans `target_functions` with `AArch64MCDecoder` to discover all `.rodata`
    /// slices referenced by relocated `ADRP` instructions.
    void discoverRodataTables(const std::vector<std::string> &target_functions);

    /// Returns the `.rela.text` entry at instruction offset `pc`, or nullptr if none.
    const KoRelaEntry *relocAt(uint64_t pc) const;

    /// Resolves the callee symbol name for a `BL` or `B` instruction at `pc`,
    /// preferring `.rela.text` over the unpatched branch immediate.
    std::string resolveCallTargetName(uint64_t pc, const DecodedAArch64Insn &inst) const;

    /// Resolves the hardware profile ID (`LiftedKoProfileId`) for a module label.
    static uint32_t resolveProfileId(const std::string &mod_label);

    // AArch64GuestImageView implementation
    uint32_t readInsn(uint64_t pc) const override;
    uint64_t getFuncExtent(uint64_t faddr) const override;
    uint64_t findFuncStart(uint64_t addr) const override;
    std::string getFuncName(uint64_t faddr) const override;
    std::vector<uint64_t> detectJumpTable(
        uint64_t faddr, uint64_t end_addr, uint64_t pc,
        const std::vector<uint64_t> &sorted_leaders,
        const std::map<uint64_t, std::vector<uint64_t>> &preds) const override;
};

} // namespace mali_bionic
