#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "lifting/elf_callgraph.hpp"

namespace mali_bionic {

/// Summary of an indirect branch (`BR Xn`) site analyzed for PIC jump tables.
struct JtVerifyFinding {
    uint64_t fn_rva = 0;
    uint64_t br_rva = 0;
    bool resolved = false;
    bool looks_like_pic_jt = false;
    size_t target_count = 0;
};

/// Recovers switch-case target RVAs for an AArch64 PIC jump table at `pc`
/// (`BR Xn` fed by `ADR` + `LDRB`/`LDRH`/`LDRSW` indexed from a `.rodata`
/// table base computed via `ADRP`+`ADD` or `ADR`, including loop-hoisted bases).
std::vector<uint64_t> detectPicJumpTable(
    const ELF64LoaderAndCallGraphPass &loader,
    uint64_t faddr,
    uint64_t end_addr,
    uint64_t pc,
    const std::vector<uint64_t> &sorted_leaders,
    const std::map<uint64_t, std::vector<uint64_t>> &preds);

/// Scans all `BR` sites in the function at `faddr` and classifies each as a
/// resolved PIC jump table, an unresolved PIC jump table, or an indirect branch.
std::vector<JtVerifyFinding> verifyJumpTablesInFunction(
    const ELF64LoaderAndCallGraphPass &loader,
    uint64_t faddr);

} // namespace mali_bionic
