// Decomposed AOT CLI pipeline runners using AotCliConfig, ChunkCache, and LiftingSession.
#include "driver/aot_pipeline.hpp"
#include "guest_memory_map.h"

#include "lifting/lifter_plugin_registry.hpp"
#include "driver/chunk_cache.hpp"
#include "driver/lifting_session.hpp"
#include "ir/lifted_ir.hpp"
#include "lifting/aarch64_ir_lifter.hpp"
#include "lifting/aarch64_mc_decoder.hpp"
#include "lifting/elf_callgraph.hpp"
#include "lifting/lifter_config.hpp"
#include "lifting/pic_jump_table.hpp"
#include "lifting/wrapper_emitter.hpp"
#include "llvm_backend.hpp"
#include "lowering/aarch64_opt_passes.hpp"
#include "lowering/bionic_llvm_passes.hpp"
#include "lowering/lowering_pipeline.hpp"
#include "mali_jit_api.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <llvm-c/Disassembler.h>

namespace mali_bionic::lifter {

namespace {

std::unique_ptr<AArch64LifterPlugin> resolveLifterPlugin(
    const std::string& plugin_name, const std::string& backend_mode = {}) {
    const std::string requested = plugin_name.empty() ? "default" : plugin_name;
    auto plugin = LifterPluginRegistry::instance().create(requested, backend_mode);
    if (!plugin && requested != "default") {
        emitDiagf(defaultStderrSink(), DiagLevel::Warning, "aot_pipeline",
                  "LifterPluginRegistry has no plugin '%s', falling back to 'default'", requested.c_str());
        plugin = LifterPluginRegistry::instance().create("default", backend_mode);
    }
    return plugin;
}

} // namespace

int runCompileIrCommand(const AotCliConfig& cli, DiagnosticSink& diag) {
    std::ifstream f(cli.input_path, std::ios::binary);
    if (!f) {
        emitDiagf(diag, DiagLevel::Error, "compile-ir", "cannot open %s", cli.input_path.c_str());
        return 1;
    }
    std::string ir_text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::string triple = cli.target_triple.empty() ? default_host_triple() : cli.target_triple;
    auto res = process_module(ir_text, triple, true, cli.opt_pipeline, "", "", cli.output_path);
    if (!res.ok) {
        emitDiagf(diag, DiagLevel::Error, "compile-ir", "error compiling %s: %s",
                  cli.input_path.c_str(), res.error_message.c_str());
        return 1;
    }
    return 0;
}

int runJitFnCommand(const AotCliConfig& cli, DiagnosticSink& diag) {
    if (mali_jit_init_session(cli.input_path.c_str(), cli.cache_dir.c_str()) != 0) {
        emitDiagf(diag, DiagLevel::Error, "jit-fn", "failed to init JIT session for %s", cli.input_path.c_str());
        return 1;
    }
    int n = mali_jit_compile_subgraph(cli.target_rva, 1, 0, nullptr, nullptr, nullptr);
    emitDiagf(diag, DiagLevel::Info, "jit-fn", "compiled %d function(s) for RVA 0x%llx",
              n, static_cast<unsigned long long>(cli.target_rva));
    return (n > 0) ? 0 : 1;
}

int runDumpFnCommand(const AotCliConfig& cli, DiagnosticSink& diag) {
        const std::string& soPath = cli.input_path;
        uint64_t rva = cli.target_rva;
        const bool asmOnly = cli.asm_only;
        const bool irOnly = cli.ir_only;
        const bool runOpt = cli.run_opt;
        LifterConfig cfg;
        if (rva >= mali_bionic::mem::kGuestLibcppBase) {
            cfg.is_libcpp = true; cfg.prefix = "libcpp"; cfg.image_base = mali_bionic::mem::kGuestLibcppBase;
            rva -= mali_bionic::mem::kGuestLibcppBase;
        } else if (rva >= mali_bionic::mem::kGuestDriverBase) {
            rva -= mali_bionic::mem::kGuestDriverBase;
        }

        auto active_plugin = resolveLifterPlugin(cli.plugin_name, cli.backend_mode);
        ELF64LoaderAndCallGraphPass loader;
        loader.domain_plugin = active_plugin.get();
        loader.closure_mode = "minimal";
        loader.closure_depth = 0;
        if (!loader.run(soPath, cfg.image_base, false)) return 1;
        uint64_t faddr = loader.findFuncStart(rva);
        if (faddr == 0) faddr = rva;
        uint64_t fsize = loader.getFuncExtent(faddr);
        if (fsize == 0) fsize = 4;

        std::string sym_name = loader.func_by_addr.count(faddr) ? loader.func_by_addr.at(faddr).first : ("sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr));
        printf("=== bionic2llvm --dump-fn: %s (rva=0x%08" PRIx64 ", va=0x%" PRIx64 ", size=0x%" PRIx64 ") ===\n",
               sym_name.c_str(), faddr, cfg.image_base + faddr, fsize);

        ensureLlvmTargetsInitialized();
        LLVMDisasmContextRef dc = LLVMCreateDisasm("aarch64-linux-gnu", nullptr, 0, nullptr, nullptr);

        std::map<std::string, size_t> plt_index_map;
        size_t pidx = 0;
        for (const auto &kv : loader.closure_plts) {
            if (!isHotInlinePltSym(kv.second) && !plt_index_map.count(kv.second)) plt_index_map[kv.second] = pidx++;
        }
        AArch64ToLLVMIRLiftingPass lifter(loader, cfg, plt_index_map, false);
        auto jt_findings = lifter.verifyJumpTablesInFunction(faddr);
        if (!jt_findings.empty()) {
            printf("Jump tables / BR sites (%zu):\n", jt_findings.size());
            for (const auto &jf : jt_findings) {
                printf("  br @ 0x%08" PRIx64 ": %s (targets=%zu)\n",
                       jf.br_rva,
                       jf.resolved ? "RESOLVED_PIC_JT" : (jf.looks_like_pic_jt ? "UNRESOLVED_PIC_JT" : "INDIRECT_BR"),
                       jf.target_count);
            }
        }

        mali_bionic::lifter::Module M("dump_fn", "x86_64-unknown-linux-gnu");
        M.emit_debug_info = cfg.emit_debug_info;
        M.debug_default_file = cfg.is_libcpp ? "libc++_shared.so" : "libGLES_mali.so";
        if (loader.has_dwarf_lines) M.debug_line_map = loader.dwarf_lines;
        auto *fn = M.create_function(cfg.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr), faddr, faddr + fsize);
        lifter.liftFunction(faddr, M, fn);

        if (runOpt) {
            std::string raw_ir = M.serialize();
            std::string tmpOut = "/tmp/bionic2llvm_dump_fn_opt.ll";
            LoweringOptions opts;
            opts.mode = LoweringMode::UserspaceBionicSo;
            opts.emit_llvm = true;
            opts.run_o2 = true;
            opts.plugin = active_plugin.get();
            LoweringResult lr = lowerIrTextToOutput(raw_ir, "dump_fn", tmpOut, opts, diag);
            if (lr.ok) {
                std::ifstream optf(tmpOut);
                std::string line;
                while (std::getline(optf, line)) printf("%s\n", line.c_str());
                std::remove(tmpOut.c_str());
            } else {
                emitDiagf(diag, DiagLevel::Error, "aot_pipeline", "IR lowering error: %s", lr.error.c_str());
            }
            if (dc) LLVMDisasmDispose(dc);
            return lr.ok ? 0 : 1;
        }

        if (!irOnly) {
            for (const auto &bb : fn->blocks) {
                printf("\n%s: (start_rva=0x%08" PRIx64 ")\n", bb->name.c_str(), bb->start_pc);
                for (const auto &[gpc, word] : bb->guest_markers) {
                    uint8_t bytes[4];
                    std::memcpy(bytes, &word, 4);
                    char dis[160] = "<invalid>";
                    if (dc) LLVMDisasmInstruction(dc, bytes, 4, gpc, dis, sizeof(dis));
                    std::string dwarf_tag;
                    if (loader.has_dwarf_lines && loader.dwarf_lines.count(gpc)) {
                        const auto &dl = loader.dwarf_lines.at(gpc);
                        dwarf_tag = "  [" + dl.file + ":" + std::to_string(dl.line) + "]";
                    }
                    printf("  ; [0x%08" PRIx64 "] %08x %s%s\n", gpc, word, dis, dwarf_tag.c_str());
                }
            }
        }
        if (!asmOnly) {
            std::string ir_dump = M.serialize();
            printf("\n%s\n", ir_dump.c_str());
        }
        if (dc) LLVMDisasmDispose(dc);
        return 0;

}

int runVerifyJtablesCommand(const AotCliConfig& cli, DiagnosticSink& /*diag*/) {
        const std::string& soPath = cli.input_path;
        auto active_plugin = resolveLifterPlugin(cli.plugin_name, cli.backend_mode);
        ELF64LoaderAndCallGraphPass loader;
        loader.domain_plugin = active_plugin.get();
        loader.closure_mode = cli.closure_mode.empty() ? "minimal" : cli.closure_mode;
        loader.closure_depth = (cli.closure_depth >= 0) ? cli.closure_depth : 2;
        if (!cli.seed_file.empty()) loader.seed_file = cli.seed_file;
        LifterConfig cfg;
        if (!loader.run(soPath, cfg.image_base, loader.closure_mode == "full")) return 1;
        std::map<std::string, size_t> plt_index_map;
        AArch64ToLLVMIRLiftingPass lifter(loader, cfg, plt_index_map, false);
        size_t total_br = 0, resolved_jt = 0, unresolved_pic = 0, indirect_br = 0;
        for (uint64_t faddr : loader.closure_funcs) {
            auto findings = lifter.verifyJumpTablesInFunction(faddr);
            for (const auto &jf : findings) {
                total_br++;
                if (jf.resolved) {
                    resolved_jt++;
                } else if (jf.looks_like_pic_jt) {
                    unresolved_pic++;
                    std::string fn_name = loader.func_by_addr.count(faddr) ? loader.func_by_addr.at(faddr).first : ("sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr));
                    printf("[VERIFY_JT] UNRESOLVED PIC JT: fn=0x%08" PRIx64 " (%s) br=0x%08" PRIx64 "\n",
                           jf.fn_rva, fn_name.c_str(), jf.br_rva);
                } else {
                    indirect_br++;
                }
            }
        }
        printf("[VERIFY_JT] Summary: %zu funcs scanned, %zu BR sites (%zu resolved PIC JTs, %zu UNRESOLVED PIC JTs, %zu non-JT indirect BRs)\n",
               loader.closure_funcs.size(), total_br, resolved_jt, unresolved_pic, indirect_br);
        return unresolved_pic == 0 ? 0 : 2;
}

int runCompileLlDirCommand(const AotCliConfig& cli, DiagnosticSink& diag) {
    ensureLlvmTargetsInitialized();
    const std::string& manifestPath = cli.input_path;
    const std::string& objPath = cli.output_path;
    const LifterConfig env_cfg = LifterConfig::fromEnvironment();
    const size_t jobs = (cli.jobs > 0) ? cli.jobs : env_cfg.jobs;
    std::string leafSafePath = cli.leaf_safe_path;
    const bool keep_ll = env_cfg.keep_ll;

    std::ifstream mf(manifestPath);
    if (!mf) {
        emitDiagf(diag, DiagLevel::Error, "compile-ll-dir", "Failed to open LL manifest: %s", manifestPath.c_str());
        return 1;
    }
    std::vector<std::string> ll_files;
    std::string line;
    while (std::getline(mf, line)) {
        if (line.empty()) continue;
        if (line.rfind("#leaf_safe ", 0) == 0) {
            if (leafSafePath.empty()) leafSafePath = line.substr(11);
            continue;
        }
        if (line[0] == '#') continue;
        ll_files.push_back(line);
    }

    std::unordered_set<std::string> externalLeafSafe;
    std::string leafSafeHash;
    if (!leafSafePath.empty() && ChunkCache::loadLeafSafeFile(leafSafePath, externalLeafSafe, leafSafeHash)) {
        std::printf("[LLVM Backend] Loaded %zu cross-chunk leaf-safe symbols from %s\n",
                    externalLeafSafe.size(), leafSafePath.c_str());
    }

    ChunkCache cache(ChunkCacheConfig{
        env_cfg.enable_chunk_cache,
        env_cfg.enable_chunk_cache ? ChunkCache::resolveDir(objPath, env_cfg.chunk_cache_dir) : std::string(),
    });
    if (cache.enabled()) cache.prepare();

    const uint64_t codegen_fp = env_cfg.codegenCacheFingerprint();
    std::printf("[LLVM Backend] Compiling %zu .ll chunks -> %s (jobs=%zu, cache=%s)...\n",
                ll_files.size(), objPath.c_str(), jobs, cache.enabled() ? cache.dir().c_str() : "disabled");
    std::fflush(stdout);

    std::vector<std::string> chunk_objs;
    std::vector<bool> chunk_is_cached;
    std::vector<pid_t> active_pids;
    size_t cache_hits = 0;
    size_t cache_misses = 0;
    int rc = 0;
    auto reap_one = [&]() {
        int status = 0;
        pid_t done = waitpid(-1, &status, 0);
        if (done > 0) {
            active_pids.erase(std::remove(active_pids.begin(), active_pids.end(), done), active_pids.end());
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) rc = 1;
        }
    };

    for (size_t idx = 0; idx < ll_files.size() && rc == 0; ++idx) {
        const std::string& llPath = ll_files[idx];
        std::string chunkOpt = llPath + ".opt.ll";
        std::string chunkObj = llPath + ".o";
        std::string cacheFinalObj;
        const std::string target_triple = cli.target_triple.empty() ? default_host_triple() : cli.target_triple;
        const std::string target_cpu = cli.cpu_arch.empty() ? LoweringOptions{}.cpu_arch : cli.cpu_arch;
        const std::string cache_arch_id = target_triple + "/" + target_cpu;
        if (cache.enabled()) {
            std::string key = ChunkCache::computeKey(
                llPath, codegen_fp, leafSafeHash, cli.plugin_name,
                cache_arch_id, ChunkCache::selfBinaryFingerprint(), cli.backend_mode);
            if (key.empty()) {
                emitDiagf(diag, DiagLevel::Error, "LLVM Backend", "failed to hash chunk IR %s", llPath.c_str());
                rc = 1;
                break;
            }
            if (cache.lookup(key, cacheFinalObj)) {
                chunk_objs.push_back(cacheFinalObj);
                chunk_is_cached.push_back(true);
                cache_hits++;
                std::printf("  [Backend %zu/%zu] CACHE HIT %s -> %s\n",
                            idx + 1, ll_files.size(), llPath.c_str(), cacheFinalObj.c_str());
                std::fflush(stdout);
                continue;
            }
            cacheFinalObj = cache.objectPathForKey(key);
            cache_misses++;
            chunkObj = cacheFinalObj;
        }
        chunk_objs.push_back(chunkObj);
        chunk_is_cached.push_back(cache.enabled());
        while (active_pids.size() >= jobs && rc == 0) reap_one();
        if (rc != 0) break;

        std::printf("  [Backend %zu/%zu] %s -> %s\n", idx + 1, ll_files.size(), llPath.c_str(), chunkObj.c_str());
        std::fflush(stdout);
        std::fflush(stderr);
        pid_t pid = fork();
        if (pid < 0) { std::perror("fork"); rc = 1; break; }
        if (pid == 0) {
            std::string emitTarget = cache.enabled()
                                         ? (cacheFinalObj + ".tmp." + std::to_string(static_cast<long>(getpid())))
                                         : chunkObj;
            auto lower_plugin = resolveLifterPlugin(cli.plugin_name, cli.backend_mode);
            LoweringOptions opts;
            opts.mode = LoweringMode::UserspaceBionicSo;
            opts.target_triple = target_triple;
            opts.cpu_arch = target_cpu;
            opts.emit_llvm = false;
            opts.run_o2 = true;
            if (keep_ll) opts.dump_opt_ll_path = chunkOpt;
            opts.external_leaf_safe = externalLeafSafe.empty() ? nullptr : &externalLeafSafe;
            opts.plugin = lower_plugin.get();
            LoweringResult lr = lowerIrFileToOutput(llPath, emitTarget, opts, diag);
            int crc = lr.ok ? 0 : 1;
            if (crc == 0 && cache.enabled()) {
                if (std::rename(emitTarget.c_str(), cacheFinalObj.c_str()) != 0) {
                    std::perror("rename chunk cache obj");
                    std::remove(emitTarget.c_str());
                    crc = 1;
                }
            }
            std::fflush(stdout);
            std::fflush(stderr);
            _exit(crc);
        }
        active_pids.push_back(pid);
    }
    while (!active_pids.empty()) reap_one();
    if (rc != 0) return rc;

    if (cache.enabled()) {
        std::printf("[LLVM Backend] Chunk cache summary: %zu hits, %zu misses (cache_dir=%s)\n",
                    cache_hits, cache_misses, cache.dir().c_str());
    }

    std::string ld_cmd = "ld -r -o \"" + objPath + "\"";
    for (const auto& co : chunk_objs) ld_cmd += " \"" + co + "\"";
    std::printf("[Link] Merging %zu chunk objects into %s...\n", chunk_objs.size(), objPath.c_str());
    int ld_rc = std::system(ld_cmd.c_str());
    if (ld_rc != 0) {
        emitDiagf(diag, DiagLevel::Error, "compile-ll-dir", "ld -r failed with exit code %d", ld_rc);
        return 1;
    }
    for (size_t i = 0; i < chunk_objs.size(); ++i) {
        if (!chunk_is_cached[i]) std::remove(chunk_objs[i].c_str());
    }
    if (!keep_ll) {
        for (const auto& ll : ll_files) std::remove(ll.c_str());
        std::remove(manifestPath.c_str());
    }
    return 0;
}

int runLiftSoCommand(const AotCliConfig& cli, DiagnosticSink& diag) {
    ensureLlvmTargetsInitialized();
    const bool is_libcpp = (cli.command == AotCliConfig::Command::LiftLibcpp);
    LifterConfig cfg;
    cfg.is_libcpp = is_libcpp;
    cfg.prefix = is_libcpp ? "libcpp" : "aot";
    cfg.plt_table_name = is_libcpp ? "g_libcpp_plt_table" : "g_aot_plt_table";
    cfg.image_base = is_libcpp ? mali_bionic::mem::kGuestLibcppBase : mali_bionic::mem::kGuestDriverBase;
    cfg.seed_all_dynsyms = is_libcpp;

    const std::string& soPath = cli.input_path;
    const std::string& outDir = cli.output_path;
    const std::string& plugin_name = cli.plugin_name;
    const std::string& backend_mode_str = cli.backend_mode;

    if (!cli.closure_mode.empty()) cfg.closure_mode = cli.closure_mode;
    if (cli.closure_depth >= 0) cfg.closure_depth = cli.closure_depth;
    if (!cli.seed_file.empty()) cfg.seed_file = cli.seed_file;
    if (!cli.bootstrap_seeds_file.empty()) cfg.bootstrap_seeds_file = cli.bootstrap_seeds_file;
    if (!cli.out_obj_name.empty()) cfg.out_obj_name = cli.out_obj_name;
    if (!cli.prefix_override.empty()) cfg.prefix = cli.prefix_override;
    cfg.relocatable_guest_base = cli.relocatable_guest_base;
    if (cli.emit_debug_info_override >= 0) cfg.emit_debug_info = (cli.emit_debug_info_override != 0);

    std::unique_ptr<AArch64LifterPlugin> active_plugin;
    if (!is_libcpp) {
        active_plugin = LifterPluginRegistry::instance().create(plugin_name, backend_mode_str);
        if (!active_plugin) {
            emitDiagf(diag, DiagLevel::Warning, "aot_pipeline",
                      "LifterPluginRegistry has no plugin '%s', falling back to 'default'", plugin_name.c_str());
            active_plugin = LifterPluginRegistry::instance().create("default", backend_mode_str);
        }
        if (!active_plugin) {
            emitDiagf(diag, DiagLevel::Error, "aot_pipeline",
                      "LifterPluginRegistry has no plugin '%s' or 'default' registered!", plugin_name.c_str());
            return 1;
        }
        if (active_plugin) {
            cfg.include_dispatch_table_roots = active_plugin->domainIncludeDispatchTableRoots();
            cfg.extra_seed_symbols = active_plugin->domainExtraSeedSymbols();
            cfg.extra_wrapper_symbols = cfg.extra_seed_symbols;
            cfg.ctx_malloc_probe_symbol = active_plugin->domainCtxMallocProbeSymbol();
            cfg.plt_symbol_overrides = active_plugin->domainPltOverrides();
        }
    }

        printf("[LLVM Pass 1] ELF64LoaderAndCallGraphPass (%s, plugin=%s, backend=%s): %s\n",
               cfg.prefix.c_str(), plugin_name.c_str(), backend_mode_str.c_str(), soPath.c_str());
        ELF64LoaderAndCallGraphPass loader;
        if (!is_libcpp) loader.domain_plugin = active_plugin.get();
        loader.closure_mode = cfg.closure_mode;
        loader.closure_depth = cfg.closure_depth;
        loader.seed_file = cfg.seed_file;
        loader.bootstrap_seeds_file = cfg.bootstrap_seeds_file;
        loader.include_dispatch_table_roots = cfg.include_dispatch_table_roots;
        loader.extra_seed_symbols = cfg.extra_seed_symbols;
        loader.ctx_malloc_probe_symbol = cfg.ctx_malloc_probe_symbol;
        if (!loader.run(soPath, cfg.image_base, cfg.seed_all_dynsyms)) {
            emitDiagf(diag, DiagLevel::Error, "aot_pipeline", "Failed to load 64-bit ELF64 AArch64 binary: %s", soPath.c_str());
            return 1;
        }
        printf("  Driver version      : %s (build-id: %s)\n", loader.driver_version.c_str(), loader.build_id_short.c_str());
        printf("  Closure mode        : %s (depth=%d, seed_file=%s, extra_seeds=%zu)\n",
               loader.closure_mode.c_str(), loader.closure_depth,
               loader.seed_file.empty() ? "(none)" : loader.seed_file.c_str(),
               loader.seed_file_loaded_count);
        printf("  Closure functions   : %zu internal functions (%zu leaf-safe), %zu PLT imports, %zu GLOB_DAT relocs\n",
               loader.closure_funcs.size(), loader.leaf_safe_funcs.size(), loader.closure_plts.size(), loader.glob_dat_relocs.size());
        std::unordered_set<std::string> externalLeafSafe;
        std::string leafSafePath = outDir + "/" + cfg.prefix + "_leaf_safe.txt";
        {
            std::vector<uint64_t> sorted_leaf(loader.leaf_safe_funcs.begin(), loader.leaf_safe_funcs.end());
            std::sort(sorted_leaf.begin(), sorted_leaf.end());
            std::ofstream lsf(leafSafePath);
            lsf << "# Whole-program leaf-safe lifted functions (" << sorted_leaf.size() << ")\n";
            for (uint64_t rva : sorted_leaf) {
                std::string sym = cfg.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(rva);
                externalLeafSafe.insert(sym);
                lsf << sym << "\n";
            }
        }
        if (!is_libcpp) {
            std::string closureRvaPath = outDir + "/" + cfg.output_prefix + "_aot_closure_rvas.txt";
            std::ofstream cf(closureRvaPath);
            cf << "# AOT closure RVAs (" << loader.closure_funcs.size() << " functions, mode=" << loader.closure_mode << ")\n";
            for (uint64_t rva : loader.closure_funcs) {
                cf << "0x" << AArch64ToLLVMIRLiftingPass::hex8(rva) << "\n";
            }
            std::string fdeIncPath = outDir + "/aot_fde_table.inc";
            std::ofstream fi(fdeIncPath);
            fi << "// Auto-generated FDE table (" << loader.func_by_addr.size() << " entries)\n";
            fi << "#ifdef AOT_FDE\n";
            for (const auto &kv : loader.func_by_addr) {
                fi << "AOT_FDE(0x" << AArch64ToLLVMIRLiftingPass::hex8(kv.first)
                   << "ULL, 0x" << std::hex << kv.second.second << std::dec
                   << "U, \"" << kv.second.first << "\")\n";
            }
            fi << "#endif\n";
            std::string globIncPath = outDir + "/aot_globals.inc";
            std::ofstream gi(globIncPath);
            gi << "// Auto-generated guest globals table\n#ifdef AOT_GLOBAL\n";
            for (const auto &kv : loader.exported_data) {
                gi << "AOT_GLOBAL(\"" << kv.first << "\", 0x" << AArch64ToLLVMIRLiftingPass::hex8(kv.second) << "ULL)\n";
            }
            gi << "#endif\n";
        }
        if (!is_libcpp) {
            printf("  Auto ctx malloc off : 0x%02" PRIx64 " | Vulkan HMI RVA: 0x%08" PRIx64 "\n", loader.ctx_malloc_offset, loader.hmi_rva);
        }

        // Build deterministic PLT dispatch table index map (0..N-1) for all non-hot PLT imports
        std::set<std::string> non_hot_syms;
        for (const auto &kv : loader.closure_plts) {
            if (!isHotInlinePltSym(kv.second) && !cfg.plt_symbol_overrides.count(kv.second)) {
                non_hot_syms.insert(kv.second);
            }
        }
        std::map<std::string, size_t> plt_index_map;
        std::vector<std::string> plt_index_list;
        plt_index_list.reserve(non_hot_syms.size());
        for (const auto &sym : non_hot_syms) {
            plt_index_map[sym] = plt_index_list.size();
            plt_index_list.push_back(sym);
        }

        // Emit PLT & GLOB_DAT manifest (.inc)
        {
            std::string incPath = outDir + "/" + cfg.output_prefix + (is_libcpp ? "_libcpp_plt_imports.inc" : "_plt_imports.inc");
            std::ofstream inc(incPath);
            std::string macroPrefix = is_libcpp ? "LIBCPP" : "MALI";
            inc << "// Auto-generated by mali_llvm_pass_driver from " << soPath << "\n";
            inc << "#ifndef " << macroPrefix << "_PLT_TABLE_COUNT\n";
            inc << "#define " << macroPrefix << "_PLT_TABLE_COUNT " << plt_index_list.size() << "\n";
            inc << "#endif\n";
            inc << "#ifdef " << macroPrefix << "_PLT_IMPORT\n";
            for (size_t i = 0; i < plt_index_list.size(); ++i) {
                inc << macroPrefix << "_PLT_IMPORT(" << i << ", \"" << plt_index_list[i] << "\")\n";
            }
            inc << "#endif\n";
            inc << "#ifdef " << macroPrefix << "_GLOB_DAT_IMPORT\n";
            for (const auto &gd : loader.glob_dat_relocs) {
                inc << macroPrefix << "_GLOB_DAT_IMPORT(0x" << std::hex << gd.r_offset << "ULL, "
                    << std::dec << gd.r_type << ", \"" << gd.sym_name << "\")\n";
            }
            inc << "#endif\n";
            printf("  Emitted manifest    : %s (%zu PLT slots, %zu GLOB_DAT)\n",
                   incPath.c_str(), plt_index_list.size(), loader.glob_dat_relocs.size());
        }

        if (is_libcpp) {
            std::string expPath = outDir + "/" + cfg.output_prefix + "_libcpp_exports.inc";
            std::ofstream exp(expPath);
            std::set<uint64_t> closure_set(loader.closure_funcs.begin(), loader.closure_funcs.end());
            exp << "// Auto-generated by mali_llvm_pass_driver from " << soPath << "\n";
            exp << "#ifdef LIBCPP_FUNC_EXPORT\n";
            size_t fn_cnt = 0;
            for (const auto &kv : loader.exported_funcs) {
                if (closure_set.count(kv.second)) {
                    char hbuf[16];
                    std::snprintf(hbuf, sizeof(hbuf), "%08" PRIx64, kv.second);
                    exp << "LIBCPP_FUNC_EXPORT(\"" << kv.first << "\", 0x" << std::hex << kv.second << "ULL, libcpp_sub_" << hbuf << ")\n";
                    fn_cnt++;
                }
            }
            exp << "#endif\n";
            exp << "#ifdef LIBCPP_DATA_EXPORT\n";
            for (const auto &kv : loader.exported_data) {
                exp << "LIBCPP_DATA_EXPORT(\"" << kv.first << "\", 0x" << std::hex << kv.second << "ULL)\n";
            }
            exp << "#endif\n";
            printf("  Emitted exports     : %s (%zu func exports, %zu data exports)\n",
                   expPath.c_str(), fn_cnt, loader.exported_data.size());
        }

        const LifterConfig env_cfg = LifterConfig::fromEnvironment();
        bool instrumentCalls = (cli.instrument_calls_override >= 0)
                                   ? (cli.instrument_calls_override != 0)
                                   : env_cfg.instrument_calls;
        cfg.instrument_calls = instrumentCalls;
        const bool emitLlOnly = cli.emit_ll_only || cli.emit_bc_only;
        const bool emitBcOnly = cli.emit_bc_only;
        const bool verifyJtables = cli.verify_jtables;
        const size_t jobs = (cli.jobs > 0) ? cli.jobs : env_cfg.jobs;
        const bool keep_ll = env_cfg.keep_ll;
        size_t chunk_mb = (cli.chunk_size_mb > 0) ? cli.chunk_size_mb : env_cfg.chunk_mb;
        size_t chunk_limit_bytes = chunk_mb * 1024ULL * 1024ULL;
        std::string objPath = outDir + "/" + (!cfg.out_obj_name.empty() ? cfg.out_obj_name : (cfg.output_prefix + (is_libcpp ? "_libcpp_lifted.o" : "_lifted.o")));

        // Remove stale monolithic/chunk artifacts before lifting
        std::remove((outDir + "/mali_mbs2_unopt.ll").c_str());
        std::remove((outDir + "/mali_mbs2_opt.ll").c_str());

        printf("[LLVM Pass 2 & 3] CFGRecoveryAndPicJumpTablePass + AArch64ToLLVMIRLiftingPass (instrument_calls=%d, chunk_mb=%zu, jobs=%zu)...\n",
               instrumentCalls ? 1 : 0, chunk_mb, jobs);

        std::vector<std::string> chunk_objs;
        size_t total_ir_bytes = 0;
        int rc = 0;
        int stat_total_instructions = 0;
        int stat_jump_tables = 0;
        int stat_simd_ops = 0;
        int stat_crypto_sha1 = 0;
        int stat_atomics = 0;

        std::vector<std::string> emitted_ll_files;
        {
            // Split the closure into per-worker slices so that lifting,
            // serialization and .ll emission run in parallel across processes.
            // Each worker owns a disjoint set of functions and emits its own
            // namespaced chunks (w<id>_chunk_NN), so no output file collides.
            const size_t nworkers = jobs > 1 ? jobs : 1;
            std::vector<std::vector<uint64_t>> slices(nworkers);
            for (size_t i = 0; i < loader.closure_funcs.size(); ++i) {
                slices[i % nworkers].push_back(loader.closure_funcs[i]);
            }

            auto chunk_paths = [&](const std::string &tag, std::string &unopt, std::string &opt, std::string &obj) {
                unopt = outDir + "/" + cfg.prefix + "_" + tag + "_unopt.ll";
                opt   = outDir + "/" + cfg.prefix + "_" + tag + "_opt.ll";
                obj   = outDir + "/" + cfg.prefix + "_" + tag + ".o";
            };

            auto compile_chunk = [&](const std::string & /*tag*/, const std::string &chunkUnopt,
                                     const std::string &chunkOpt, const std::string &chunkObj) -> int {
                LoweringOptions opts;
                opts.mode = LoweringMode::UserspaceBionicSo;
                opts.emit_llvm = false;
                opts.run_o2 = true;
                if (keep_ll) opts.dump_opt_ll_path = chunkOpt;
                opts.external_leaf_safe = externalLeafSafe.empty() ? nullptr : &externalLeafSafe;
                opts.plugin = active_plugin.get();
                LoweringResult lr = lowerIrFileToOutput(chunkUnopt, chunkObj, opts, diag);
                return lr.ok ? 0 : 1;
            };

            // Lift one slice of the closure and emit its chunks. Returns 0 on
            // success; produced .ll/.o paths are appended to ll_out/obj_out and
            // a compact stats line is written to stats_line.
            auto run_worker = [&](size_t wid, const std::vector<uint64_t> &slice,
                                  std::vector<std::string> &ll_out,
                                  std::vector<std::string> &obj_out,
                                  std::string &stats_line,
                                  std::map<std::string, int> &unhandled_out) -> int {
                AArch64ToLLVMIRLiftingPass lifter(loader, cfg, plt_index_map, instrumentCalls);
                const std::string tag_prefix = (nworkers > 1) ? ("w" + std::to_string(wid) + "_") : "";
                int wrc = 0;
                size_t worker_ir_bytes = 0;
                lifter.generateChunkedModulesRange(slice, chunk_limit_bytes, tag_prefix, wid == 0,
                    [&](const std::string &tag, const mali_bionic::lifter::Module &mod, size_t funcs_done, size_t total_funcs) {
                        if (wrc != 0) return;
                        std::string chunkUnopt, chunkOpt, chunkObj;
                        chunk_paths(tag, chunkUnopt, chunkOpt, chunkObj);
                        const bool useDirectInMem = (cli.direct_llvm_lowering || cfg.direct_llvm_lowering) &&
                                                    !emitLlOnly && !emitBcOnly && !keep_ll;
                        if (useDirectInMem) {
                            LiftingSession direct_session(cfg, active_plugin.get(), diag);
                            int drc = direct_session.lowerInMemoryModule(
                                const_cast<mali_bionic::lifter::Module &>(mod),
                                chunkObj.c_str(), /*emit_llvm=*/false, cli.run_o2,
                                nullptr);
                            if (drc != 0) {
                                wrc = drc;
                            } else {
                                obj_out.push_back(chunkObj);
                            }
                            return;
                        }
                        // Stream the IR straight to disk instead of materializing
                        // a full std::string copy of the chunk in memory.
                        size_t irBytes = mod.serialize_to_file(chunkUnopt);
                        if (irBytes == 0) {
                            emitDiagf(diag, DiagLevel::Error, "aot_pipeline", "Error writing %s", chunkUnopt.c_str());
                            wrc = 1;
                            return;
                        }
                        worker_ir_bytes += irBytes;
                        double pct = total_funcs ? (100.0 * static_cast<double>(funcs_done) / static_cast<double>(total_funcs)) : 100.0;
                        printf("  [Chunk %s | %zu/%zu funcs (%.1f%%)] %zu bytes IR -> %s\n",
                               tag.c_str(), funcs_done, total_funcs, pct, irBytes,
                               emitLlOnly ? chunkUnopt.c_str() : chunkObj.c_str());
                        std::fflush(stdout);

                        if (emitBcOnly) {
                            std::string chunkBc = outDir + "/" + cfg.prefix + "_" + tag + "_unopt.bc";
                            LoweringOptions bc_opts;
                            bc_opts.mode = LoweringMode::BitcodeOnly;
                            bc_opts.out_bc_path = chunkBc;
                            LoweringResult lr = lowerIrFileToOutput(chunkUnopt, chunkBc, bc_opts, diag);
                            if (!lr.ok) {
                                wrc = 1;
                                return;
                            }
                            if (!keep_ll) std::remove(chunkUnopt.c_str());
                            ll_out.push_back(chunkBc);
                            return;
                        }
                        if (emitLlOnly) {
                            ll_out.push_back(chunkUnopt);
                            return;
                        }

                        int crc = compile_chunk(tag, chunkUnopt, chunkOpt, chunkObj);
                        if (crc != 0) {
                            wrc = crc;
                        } else {
                            obj_out.push_back(chunkObj);
                            if (!keep_ll) std::remove(chunkUnopt.c_str());
                        }
                    });

                char sbuf[256];
                std::snprintf(sbuf, sizeof(sbuf), "%d %d %d %d %d %zu %d",
                              lifter.stats.total_instructions, lifter.stats.jump_tables_lowered,
                              lifter.stats.simd_ops_lifted, lifter.stats.crypto_sha1_lifted,
                              lifter.stats.atomic_ops_lifted, worker_ir_bytes,
                              lifter.stats.unhandled_instructions);
                stats_line = sbuf;
                unhandled_out = lifter.stats.unhandled_opcode_counts;
                return wrc;
            };

            int stat_unhandled_insns = 0;
            std::map<std::string, int> stat_unhandled_opcodes;
            auto accumulate_stats = [&](const std::string &stats_line) {
                int ti = 0, jt = 0, so = 0, cs = 0, ao = 0, uh = 0;
                size_t tib = 0;
                if (std::sscanf(stats_line.c_str(), "%d %d %d %d %d %zu %d", &ti, &jt, &so, &cs, &ao, &tib, &uh) >= 6) {
                    stat_total_instructions += ti;
                    stat_jump_tables += jt;
                    stat_simd_ops += so;
                    stat_crypto_sha1 += cs;
                    stat_atomics += ao;
                    total_ir_bytes += tib;
                    stat_unhandled_insns += uh;
                }
            };

            if (nworkers == 1) {
                std::string stats_line;
                std::map<std::string, int> uh_map;
                int wrc = run_worker(0, slices[0], emitted_ll_files, chunk_objs, stats_line, uh_map);
                accumulate_stats(stats_line);
                for (const auto &kv : uh_map) stat_unhandled_opcodes[kv.first] += kv.second;
                if (wrc != 0) rc = wrc;
            } else {
                std::vector<pid_t> pids;
                for (size_t w = 0; w < nworkers; ++w) {
                    std::fflush(stdout);
                    std::fflush(stderr);
                    pid_t pid = fork();
                    if (pid < 0) {
                        perror("fork");
                        rc = 1;
                        break;
                    }
                    if (pid == 0) {
                        std::vector<std::string> ll_out, obj_out;
                        std::string stats_line;
                        std::map<std::string, int> uh_map;
                        int wrc = run_worker(w, slices[w], ll_out, obj_out, stats_line, uh_map);
                        std::string mfPath = outDir + "/" + cfg.prefix + "_worker_" + std::to_string(w) + ".manifest";
                        std::ofstream mf(mfPath);
                        mf << "#stats " << stats_line << "\n";
                        for (const auto &kv : uh_map) mf << "#unhandled " << kv.first << " " << kv.second << "\n";
                        for (const auto &p : ll_out) mf << p << "\n";
                        for (const auto &p : obj_out) mf << p << "\n";
                        mf.close();
                        std::fflush(stdout);
                        std::fflush(stderr);
                        _exit(wrc);
                    }
                    pids.push_back(pid);
                }
                for (pid_t pid : pids) {
                    int status = 0;
                    if (waitpid(pid, &status, 0) > 0) {
                        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) rc = 1;
                    }
                }
                for (size_t w = 0; w < nworkers; ++w) {
                    std::string mfPath = outDir + "/" + cfg.prefix + "_worker_" + std::to_string(w) + ".manifest";
                    std::ifstream mf(mfPath);
                    std::string line;
                    while (std::getline(mf, line)) {
                        if (line.empty()) continue;
                        if (line.rfind("#stats ", 0) == 0) {
                            accumulate_stats(line.substr(7));
                        } else if (line.rfind("#unhandled ", 0) == 0) {
                            std::string rest = line.substr(11);
                            size_t sp = rest.rfind(' ');
                            if (sp != std::string::npos) {
                                stat_unhandled_opcodes[rest.substr(0, sp)] += std::atoi(rest.substr(sp + 1).c_str());
                            }
                        } else if (emitLlOnly) {
                            emitted_ll_files.push_back(line);
                        } else {
                            chunk_objs.push_back(line);
                        }
                    }
                    std::remove(mfPath.c_str());
                }
            }

            printf("  Lifted instructions : %d (%d PIC jump tables, %d SIMD ops, %d Crypto SHA-1 ops, %d Atomics, %d Unhandled, total_ir=%zu bytes across %zu chunks)\n",
                   stat_total_instructions, stat_jump_tables, stat_simd_ops,
                   stat_crypto_sha1, stat_atomics, stat_unhandled_insns, total_ir_bytes,
                   emitLlOnly ? emitted_ll_files.size() : chunk_objs.size());
            int max_uh = cli.max_unhandled;
            if (max_uh < 0) {
                if (const char *env_uh = std::getenv("MALI_AOT_MAX_UNHANDLED")) {
                    max_uh = std::atoi(env_uh);
                }
            }
            const char *dump_uh = std::getenv("MALI_AOT_DUMP_UNHANDLED");
            if (dump_uh && dump_uh[0] == '1' && !stat_unhandled_opcodes.empty()) {
                std::vector<std::pair<int, std::string>> ranked;
                ranked.reserve(stat_unhandled_opcodes.size());
                for (const auto &kv : stat_unhandled_opcodes) {
                    ranked.emplace_back(kv.second, kv.first);
                }
                std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
                    return a.first != b.first ? a.first > b.first : a.second < b.second;
                });
                printf("  [MALI_AOT_DUMP_UNHANDLED] Ranked unhandled opcodes (%zu distinct, %d total):\n",
                       ranked.size(), stat_unhandled_insns);
                for (const auto &kv : ranked) {
                    printf("    %6d  %s\n", kv.first, kv.second.c_str());
                }
            }
            if (max_uh >= 0 && stat_unhandled_insns > max_uh) {
                emitDiagf(diag, DiagLevel::Error, "AotPipeline",
                          "Unhandled instruction count %d exceeds --max-unhandled=%d",
                          stat_unhandled_insns, max_uh);
                rc = 1;
            }
        }
        if (rc != 0) return rc;

        if (emitLlOnly) {
            std::string mfPath = outDir + "/" + cfg.prefix + "_ll_manifest.txt";
            std::ofstream mf(mfPath);
            if (!externalLeafSafe.empty()) {
                mf << "#leaf_safe " << leafSafePath << "\n";
            }
            for (const auto &lf : emitted_ll_files) mf << lf << "\n";
            printf("[Frontend+MiddleEnd] Wrote %zu lowered .ll chunks -> %s (leaf_safe=%zu)\n",
                   emitted_ll_files.size(), mfPath.c_str(), externalLeafSafe.size());
            return 0;
        }

        std::string ld_cmd = "ld -r -o \"" + objPath + "\"";
        for (const auto &co : chunk_objs) {
            ld_cmd += " \"" + co + "\"";
        }
        printf("[Link] Merging %zu chunk objects into %s...\n", chunk_objs.size(), objPath.c_str());
        int ld_rc = std::system(ld_cmd.c_str());
        if (ld_rc != 0) {
            emitDiagf(diag, DiagLevel::Error, "aot_pipeline", "ld -r failed with exit code %d", ld_rc);
            return 1;
        }
        for (const auto &co : chunk_objs) {
            std::remove(co.c_str());
        }
        return 0;

}

int runLowerSingleFileCommand(const AotCliConfig& cli, DiagnosticSink& diag) {
    LoweringOptions opts;
    opts.mode = LoweringMode::UserspaceBionicSo;
    opts.emit_llvm = cli.emit_llvm;
    opts.run_o2 = cli.run_o2;
    LoweringResult lr = lowerIrFileToOutput(cli.input_path, cli.output_path, opts, diag);
    return lr.ok ? 0 : 1;
}

} // namespace mali_bionic::lifter
