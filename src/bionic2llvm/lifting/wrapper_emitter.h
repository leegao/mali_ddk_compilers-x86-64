#pragma once

#include <cstdint>
#include <set>
#include <string>

#include "lifting/elf_callgraph.h"
#include "lifting/lifter_config.h"
#include "llvm_ir.hpp"

namespace mali_bionic {

/// Emits a single `aot_<wname>(ptr %c)` entrypoint wrapper into `M` that
/// dispatches directly to `aot_sub_<rva>` when `rva` is in `func_set`, or
/// falls back to `mali_jit_dispatch` otherwise.
void emitAotWrapper(ultrs::llvm_ir::Module &M,
                    const LifterConfig &cfg,
                    const std::set<uint64_t> &func_set,
                    const std::string &wname,
                    uint64_t rva);

/// Populates `M` with the dynamic per-module init-array dispatchers, AOT
/// entrypoint wrappers (`aot_*`), and partitioned `@<prefix>_indirect_dispatch`
/// switch tables. Static Bionic runtime helpers (`__mali_cxa_guard_*`,
/// `__mali_next_prime`, `__mali_sysconf_bionic`, `__mali_ahb_stub`) live in
/// the shared `lifting/bionic_runtime_helpers.ll` module instead of being
/// duplicated here.
void buildWrappersAndRuntime(ultrs::llvm_ir::Module &M,
                             const ELF64LoaderAndCallGraphPass &loader,
                             const LifterConfig &cfg,
                             const std::set<uint64_t> &func_set);

} // namespace mali_bionic
