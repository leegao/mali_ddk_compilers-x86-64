// CLI driver for bionic2llvm (AArch64-to-LLVM-IR & Native Object Lifter).
// Delegates ELF loading & call-graph closure to elf_callgraph.{h,cpp},
// AArch64 frontend decoding to aarch64_mc_decoder.{h,cpp} (LLVM MCDisassembler),
// IR lifting to aarch64_ir_lifter.{h,cpp} / aarch64_ir_lifter_simd.cpp,
// and Bionic-to-glibc LLVM passes to bionic_llvm_passes.{h,cpp}.

#include "lifting/aarch64_ir_lifter.h"
#include "lifting/aarch64_mc_decoder.h"
#include "lowering/bionic_llvm_passes.h"
#include "lifting/elf_callgraph.h"
#include "lifting/lifter_config.h"
#include "ddk_compiler_plugin.h"
#include "ddk_vulkan_icd_plugin.h"
#include "mali_jit_api.h"
#include "llvm_backend.hpp"
#include "llvm_ir.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#include <llvm/Support/SHA256.h>
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/Disassembler.h>
#include <llvm-c/Error.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

using namespace mali_bionic;

namespace {

constexpr const char *kChunkCacheVersionTag = "mali_bionic_chunk_cache_v26_1";

std::string bytesToHex(const std::array<uint8_t, 32> &digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out[2 * i] = kHex[(digest[i] >> 4) & 0xfU];
        out[2 * i + 1] = kHex[digest[i] & 0xfU];
    }
    return out;
}

bool fileIsNonEmpty(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

void touchFileMtime(const std::string &path) {
    utimensat(AT_FDCWD, path.c_str(), nullptr, 0);
}

std::string parentDirOf(const std::string &path) {
    auto slash = path.find_last_of('/');
    return (slash == std::string::npos) ? std::string(".") : path.substr(0, slash);
}

bool ensureDirExists(const std::string &dir) {
    if (dir.empty()) return false;
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    return mkdir(dir.c_str(), 0755) == 0 || (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
}

void hashFileInto(llvm::SHA256 &hasher, const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    char buf[65536];
    while (f) {
        f.read(buf, sizeof(buf));
        std::streamsize n = f.gcount();
        if (n > 0) {
            hasher.update(llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(buf),
                                                  static_cast<size_t>(n)));
        }
    }
}

std::string computeChunkCacheKey(const std::string &llPath, const std::string &leafSafeHash) {
    llvm::SHA256 hasher;
    auto feedStr = [&](const char *s) {
        hasher.update(llvm::StringRef(s ? s : ""));
        const uint8_t sep = 0;
        hasher.update(llvm::ArrayRef<uint8_t>(&sep, 1));
    };
    feedStr(kChunkCacheVersionTag);
    const LifterConfig env_cfg = LifterConfig::fromEnvironment();
    const uint64_t fp = env_cfg.codegenCacheFingerprint();
    hasher.update(llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(&fp), sizeof(fp)));
    feedStr(leafSafeHash.c_str());
    hashFileInto(hasher, llPath);
    return bytesToHex(hasher.final());
}

bool loadLeafSafeFile(const std::string &path,
                      std::unordered_set<std::string> &outFuncs,
                      std::string &outHash) {
    std::ifstream in(path);
    if (!in) return false;
    llvm::SHA256 hasher;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        outFuncs.insert(line);
        hasher.update(llvm::StringRef(line));
        const uint8_t nl = '\n';
        hasher.update(llvm::ArrayRef<uint8_t>(&nl, 1));
    }
    outHash = bytesToHex(hasher.final());
    return true;
}

bool chunkCacheEnabled() {
    return LifterConfig::fromEnvironment().enable_chunk_cache;
}

std::string resolveChunkCacheDir(const std::string &objPath) {
    const LifterConfig env_cfg = LifterConfig::fromEnvironment();
    if (!env_cfg.chunk_cache_dir.empty()) {
        return env_cfg.chunk_cache_dir;
    }
    return parentDirOf(objPath) + "/.chunk_cache";
}

} // namespace

int mali_llvm_passes_main(int argc, char **argv) {
    if (argc >= 4 && std::strcmp(argv[1], "--dump-fn") == 0) {
        std::string soPath = argv[2];
        uint64_t rva = std::strtoull(argv[3], nullptr, 16);
        bool asmOnly = false, irOnly = false, runOpt = false;
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--asm-only") == 0) asmOnly = true;
            else if (std::strcmp(argv[i], "--ir-only") == 0) irOnly = true;
            else if (std::strcmp(argv[i], "--opt") == 0) runOpt = true;
        }
        LifterConfig cfg;
        if (rva >= 0x500000000ULL) {
            cfg.is_libcpp = true; cfg.prefix = "libcpp"; cfg.image_base = 0x500000000ULL;
            rva -= 0x500000000ULL;
        } else if (rva >= 0x400000000ULL) {
            rva -= 0x400000000ULL;
        }

        ELF64LoaderAndCallGraphPass loader;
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

        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64Disassembler();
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

        ultrs::llvm_ir::Module M("dump_fn", "x86_64-unknown-linux-gnu");
        M.emit_debug_info = cfg.emit_debug_info;
        M.debug_default_file = cfg.is_libcpp ? "libc++_shared.so" : "libGLES_mali.so";
        if (loader.has_dwarf_lines) M.debug_line_map = loader.dwarf_lines;
        auto *fn = M.create_function(cfg.prefix + "_sub_" + AArch64ToLLVMIRLiftingPass::hex8(faddr), faddr, faddr + fsize);
        lifter.liftFunction(faddr, M, fn);

        if (runOpt) {
            std::string raw_ir = M.serialize();
            LLVMContextRef C = LLVMContextCreate();
            LLVMMemoryBufferRef mb = LLVMCreateMemoryBufferWithMemoryRangeCopy(raw_ir.data(), raw_ir.size(), "dump_fn");
            LLVMModuleRef LM = nullptr;
            char *errMsg = nullptr;
            if (LLVMParseIRInContext(C, mb, &LM, &errMsg) == 0) {
                std::string tmpOut = "/tmp/bionic2llvm_dump_fn_opt.ll";
                runLoweringAndCodegenOnModule(LM, tmpOut.c_str(), true, true, nullptr);
                std::ifstream optf(tmpOut);
                std::string line;
                while (std::getline(optf, line)) printf("%s\n", line.c_str());
                std::remove(tmpOut.c_str());
                LLVMDisposeModule(LM);
            } else {
                fprintf(stderr, "IR parse error: %s\n", errMsg ? errMsg : "unknown");
            }
            LLVMContextDispose(C);
            if (dc) LLVMDisasmDispose(dc);
            return 0;
        }

        for (const auto &bb : fn->blocks) {
            printf("\n%s: (start_rva=0x%08" PRIx64 ")\n", bb->name.c_str(), bb->start_pc);
            for (const auto &inst : bb->insts) {
                if (inst.dead) continue;
                if (inst.tag == ultrs::llvm_ir::OpTag::GuestInsnMarker) {
                    if (!irOnly) {
                        uint8_t bytes[4];
                        std::memcpy(bytes, &inst.insn_word, 4);
                        char dis[160] = "<invalid>";
                        if (dc) LLVMDisasmInstruction(dc, bytes, 4, inst.guest_pc, dis, sizeof(dis));
                        std::string dwarf_tag;
                        if (loader.has_dwarf_lines && loader.dwarf_lines.count(inst.guest_pc)) {
                            const auto &dl = loader.dwarf_lines.at(inst.guest_pc);
                            dwarf_tag = "  [" + dl.file + ":" + std::to_string(dl.line) + "]";
                        }
                        printf("  ; [0x%08" PRIx64 "] %08x %s%s\n", inst.guest_pc, inst.insn_word, dis, dwarf_tag.c_str());
                    }
                    continue;
                }
                if (!asmOnly && !inst.text.empty()) {
                    printf("    %s\n", inst.text.c_str());
                }
            }
        }
        if (dc) LLVMDisasmDispose(dc);
        return 0;
    }

    if (argc >= 3 && std::strcmp(argv[1], "--verify-jtables") == 0) {
        std::string soPath = argv[2];
        ELF64LoaderAndCallGraphPass loader;
        loader.closure_mode = "minimal";
        loader.closure_depth = 2;
        for (int i = 3; i < argc; ++i) {
            if (std::strcmp(argv[i], "--closure-mode") == 0 && i + 1 < argc) loader.closure_mode = argv[++i];
            else if (std::strcmp(argv[i], "--closure-depth") == 0 && i + 1 < argc) loader.closure_depth = std::atoi(argv[++i]);
            else if (std::strcmp(argv[i], "--seed-file") == 0 && i + 1 < argc) loader.seed_file = argv[++i];
        }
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
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
    LLVMInitializeX86AsmParser();

    // Mode 1c: Single-function or subgraph JIT CLI: --jit-fn <libGLES_mali.so> <rva_hex> <out_cache_dir>
    if (argc >= 5 && std::strcmp(argv[1], "--jit-fn") == 0) {
        std::string soPath = argv[2];
        uint64_t rva = std::strtoull(argv[3], nullptr, 0);
        if (rva >= 0x400000000ULL) rva -= 0x400000000ULL;
        std::string cacheDir = argv[4];
        if (mali_jit_init_session(soPath.c_str(), cacheDir.c_str()) != 0) return 1;
        int n = mali_jit_compile_subgraph(rva, 1, 0, nullptr, nullptr, nullptr);
        return (n > 0) ? 0 : 1;
    }

    // Mode 1b: Standalone Backend --compile-ll-dir <manifest.txt> <out.o> [-j N]
    if (argc >= 4 && std::strcmp(argv[1], "--compile-ll-dir") == 0) {
        std::string manifestPath = argv[2];
        std::string objPath = argv[3];
        const LifterConfig env_cfg = LifterConfig::fromEnvironment();
        size_t jobs = env_cfg.jobs;
        std::string leafSafePath;
        for (int i = 4; i < argc; ++i) {
            if ((std::strcmp(argv[i], "-j") == 0 || std::strcmp(argv[i], "--jobs") == 0) && i + 1 < argc) {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
                if (parsed >= 1) jobs = parsed;
            } else if (std::strncmp(argv[i], "-j", 2) == 0 && argv[i][2] >= '0' && argv[i][2] <= '9') {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[i] + 2, nullptr, 10));
                if (parsed >= 1) jobs = parsed;
            } else if (std::strcmp(argv[i], "--leaf-safe") == 0 && i + 1 < argc) {
                leafSafePath = argv[++i];
            } else if (std::strncmp(argv[i], "--leaf-safe=", 12) == 0) {
                leafSafePath = argv[i] + 12;
            }
        }
        bool keep_ll = env_cfg.keep_ll;

        std::ifstream mf(manifestPath);
        if (!mf) {
            fprintf(stderr, "Failed to open LL manifest: %s\n", manifestPath.c_str());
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
        if (!leafSafePath.empty() && loadLeafSafeFile(leafSafePath, externalLeafSafe, leafSafeHash)) {
            printf("[LLVM Backend] Loaded %zu cross-chunk leaf-safe symbols from %s\n",
                   externalLeafSafe.size(), leafSafePath.c_str());
        }

        const bool useCache = chunkCacheEnabled();
        const std::string cacheDir = useCache ? resolveChunkCacheDir(objPath) : std::string();
        if (useCache) ensureDirExists(cacheDir);

        printf("[LLVM Backend] Compiling %zu .ll chunks -> %s (jobs=%zu, cache=%s)...\n",
               ll_files.size(), objPath.c_str(), jobs, useCache ? cacheDir.c_str() : "disabled");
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
            const std::string &llPath = ll_files[idx];
            std::string chunkOpt = llPath + ".opt.ll";
            std::string chunkObj = llPath + ".o";
            std::string cacheFinalObj;
            if (useCache) {
                std::string key = computeChunkCacheKey(llPath, leafSafeHash);
                cacheFinalObj = cacheDir + "/" + key + ".o";
                if (fileIsNonEmpty(cacheFinalObj)) {
                    touchFileMtime(cacheFinalObj);
                    chunk_objs.push_back(cacheFinalObj);
                    chunk_is_cached.push_back(true);
                    cache_hits++;
                    printf("  [Backend %zu/%zu] CACHE HIT %s -> %s\n",
                           idx + 1, ll_files.size(), llPath.c_str(), cacheFinalObj.c_str());
                    std::fflush(stdout);
                    continue;
                }
                cache_misses++;
                chunkObj = cacheFinalObj;
            }
            chunk_objs.push_back(chunkObj);
            chunk_is_cached.push_back(useCache);
            while (active_pids.size() >= jobs && rc == 0) reap_one();
            if (rc != 0) break;

            printf("  [Backend %zu/%zu] %s -> %s\n", idx + 1, ll_files.size(), llPath.c_str(), chunkObj.c_str());
            std::fflush(stdout);
            std::fflush(stderr);
            pid_t pid = fork();
            if (pid < 0) { perror("fork"); rc = 1; break; }
            if (pid == 0) {
                LLVMMemoryBufferRef memBuf = nullptr;
                char *errMsg = nullptr;
                if (LLVMCreateMemoryBufferWithContentsOfFile(llPath.c_str(), &memBuf, &errMsg) != 0) {
                    fprintf(stderr, "Error reading %s: %s\n", llPath.c_str(), errMsg ? errMsg : "unknown");
                    _exit(1);
                }
                LLVMContextRef C = LLVMContextCreate();
                LLVMModuleRef M = nullptr;
                const bool isBitcode = (llPath.size() >= 3 && llPath.compare(llPath.size() - 3, 3, ".bc") == 0);
                if (isBitcode) {
                    if (LLVMParseBitcodeInContext2(C, memBuf, &M) != 0) {
                        fprintf(stderr, "LLVM Bitcode Parse Error (%s)\n", llPath.c_str());
                        LLVMDisposeMemoryBuffer(memBuf);
                        LLVMContextDispose(C);
                        _exit(1);
                    }
                    LLVMDisposeMemoryBuffer(memBuf);
                } else {
                    if (LLVMParseIRInContext(C, memBuf, &M, &errMsg) != 0) {
                        fprintf(stderr, "LLVM IR Parse Error (%s): %s\n", llPath.c_str(), errMsg ? errMsg : "unknown");
                        LLVMContextDispose(C);
                        _exit(1);
                    }
                }
                std::string emitTarget = useCache
                                             ? (cacheFinalObj + ".tmp." + std::to_string(static_cast<long>(getpid())))
                                             : chunkObj;
                DdkVulkanIcdLifterPlugin vk_lower_plugin(DdkVulkanIcdLifterPlugin::Options{});
                int crc = runLoweringAndCodegenOnModule(
                    M,
                    emitTarget.c_str(),
                    false,
                    true,
                    keep_ll ? chunkOpt.c_str() : nullptr,
                    false,
                    false,
                    externalLeafSafe.empty() ? nullptr : &externalLeafSafe,
                    &vk_lower_plugin);
                LLVMDisposeModule(M);
                LLVMContextDispose(C);
                if (crc == 0 && useCache) {
                    if (std::rename(emitTarget.c_str(), cacheFinalObj.c_str()) != 0) {
                        perror("rename chunk cache obj");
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

        if (useCache) {
            printf("[LLVM Backend] Chunk cache summary: %zu hits, %zu misses (cache_dir=%s)\n",
                   cache_hits, cache_misses, cacheDir.c_str());
        }

        std::string ld_cmd = "ld -r -o \"" + objPath + "\"";
        for (const auto &co : chunk_objs) ld_cmd += " \"" + co + "\"";
        printf("[Link] Merging %zu chunk objects into %s...\n", chunk_objs.size(), objPath.c_str());
        int ld_rc = std::system(ld_cmd.c_str());
        if (ld_rc != 0) {
            fprintf(stderr, "ld -r failed with exit code %d\n", ld_rc);
            return 1;
        }
        for (size_t i = 0; i < chunk_objs.size(); ++i) {
            if (!chunk_is_cached[i]) std::remove(chunk_objs[i].c_str());
        }
        if (!keep_ll) {
            for (const auto &ll : ll_files) std::remove(ll.c_str());
            std::remove(manifestPath.c_str());
        }
        return 0;
    }

    // Mode 1: Full C++ 6-Pass Pipeline directly from 64-bit libGLES_mali.so or libc++_shared.so
    // Usage: mali_llvm_pass_driver --lift-so <libGLES_mali.so> <out_dir> [--emit-ll-only]
    //        mali_llvm_pass_driver --lift-libcpp <libc++_shared.so> <out_dir> [--emit-ll-only]
    if (argc >= 4 && (std::strcmp(argv[1], "--lift-so") == 0 || std::strcmp(argv[1], "--lift-libcpp") == 0)) {
        bool is_libcpp = (std::strcmp(argv[1], "--lift-libcpp") == 0);
        LifterConfig cfg;
        cfg.is_libcpp = is_libcpp;
        cfg.prefix = is_libcpp ? "libcpp" : "aot";
        cfg.plt_table_name = is_libcpp ? "g_libcpp_plt_table" : "g_aot_plt_table";
        cfg.image_base = is_libcpp ? 0x500000000ULL : 0x400000000ULL;
        cfg.seed_all_dynsyms = is_libcpp;

        std::string soPath = argv[2];
        std::string outDir = argv[3];
        std::string plugin_name = "default";
        std::string backend_mode_str = "default";

        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--closure-mode") == 0 && i + 1 < argc) {
                cfg.closure_mode = argv[++i];
            } else if (std::strncmp(argv[i], "--closure-mode=", 15) == 0) {
                cfg.closure_mode = argv[i] + 15;
            } else if (std::strcmp(argv[i], "--closure-depth") == 0 && i + 1 < argc) {
                cfg.closure_depth = std::atoi(argv[++i]);
            } else if (std::strncmp(argv[i], "--closure-depth=", 16) == 0) {
                cfg.closure_depth = std::atoi(argv[i] + 16);
            } else if (std::strcmp(argv[i], "--seed-file") == 0 && i + 1 < argc) {
                cfg.seed_file = argv[++i];
            } else if (std::strncmp(argv[i], "--seed-file=", 12) == 0) {
                cfg.seed_file = argv[i] + 12;
            } else if (std::strcmp(argv[i], "--bootstrap-seeds") == 0 && i + 1 < argc) {
                cfg.bootstrap_seeds_file = argv[++i];
            } else if (std::strncmp(argv[i], "--bootstrap-seeds=", 18) == 0) {
                cfg.bootstrap_seeds_file = argv[i] + 18;
            } else if (std::strcmp(argv[i], "--plugin=ddk_compiler") == 0 ||
                       std::strcmp(argv[i], "--cmpbe-only") == 0) {
                plugin_name = "ddk_compiler";
            } else if (std::strcmp(argv[i], "--plugin=ddk_vulkan_icd") == 0) {
                plugin_name = "ddk_vulkan_icd";
            } else if (std::strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) {
                plugin_name = argv[++i];
            } else if (std::strcmp(argv[i], "--backend-mode") == 0 && i + 1 < argc) {
                backend_mode_str = argv[++i];
            } else if (std::strncmp(argv[i], "--backend-mode=", 15) == 0) {
                backend_mode_str = argv[i] + 15;
            } else if (std::strcmp(argv[i], "--out-obj-name") == 0 && i + 1 < argc) {
                cfg.out_obj_name = argv[++i];
            } else if (std::strncmp(argv[i], "--out-obj-name=", 15) == 0) {
                cfg.out_obj_name = argv[i] + 15;
            }
        }

        if (plugin_name == "ddk_compiler") {
            cfg.include_dispatch_table_roots = false;
            cfg.extra_seed_symbols = DdkCompilerLifterPlugin::compilerSeedSymbols();
            cfg.extra_wrapper_symbols = DdkCompilerLifterPlugin::compilerSeedSymbols();
            cfg.ctx_malloc_probe_symbol = DdkCompilerLifterPlugin::ctxMallocProbeSymbol();
        } else if (plugin_name == "ddk_vulkan_icd") {
            cfg.include_dispatch_table_roots = true;
            cfg.extra_seed_symbols = DdkVulkanIcdLifterPlugin::vulkanSeedSymbols();
            cfg.extra_wrapper_symbols = DdkVulkanIcdLifterPlugin::vulkanSeedSymbols();
            cfg.ctx_malloc_probe_symbol = DdkCompilerLifterPlugin::ctxMallocProbeSymbol();
            DdkVulkanIcdLifterPlugin::Options vk_opts;
            vk_opts.backend_mode = (backend_mode_str == "uapi" || backend_mode_str == "uapi_passthrough")
                                       ? VulkanBackendLoweringMode::UapiPassthrough
                                       : VulkanBackendLoweringMode::KbaseEmuDirect;
            DdkVulkanIcdLifterPlugin vk_plugin(vk_opts);
            cfg.plt_symbol_overrides = vk_plugin.buildPltOverrides();
        } else if (!is_libcpp) {
            cfg.include_dispatch_table_roots = true;
            cfg.extra_seed_symbols = DdkVulkanIcdLifterPlugin::vulkanSeedSymbols();
            cfg.extra_wrapper_symbols = DdkVulkanIcdLifterPlugin::vulkanSeedSymbols();
            cfg.ctx_malloc_probe_symbol = DdkCompilerLifterPlugin::ctxMallocProbeSymbol();
        }

        printf("[LLVM Pass 1] ELF64LoaderAndCallGraphPass (%s, plugin=%s, backend=%s): %s\n",
               cfg.prefix.c_str(), plugin_name.c_str(), backend_mode_str.c_str(), soPath.c_str());
        ELF64LoaderAndCallGraphPass loader;
        loader.closure_mode = cfg.closure_mode;
        loader.closure_depth = cfg.closure_depth;
        loader.seed_file = cfg.seed_file;
        loader.bootstrap_seeds_file = cfg.bootstrap_seeds_file;
        loader.include_dispatch_table_roots = cfg.include_dispatch_table_roots;
        loader.extra_seed_symbols = cfg.extra_seed_symbols;
        loader.ctx_malloc_probe_symbol = cfg.ctx_malloc_probe_symbol;
        if (!loader.run(soPath, cfg.image_base, cfg.seed_all_dynsyms)) {
            fprintf(stderr, "Failed to load 64-bit ELF64 AArch64 binary: %s\n", soPath.c_str());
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
        bool instrumentCalls = env_cfg.instrument_calls;
        bool emitLlOnly = false;
        bool emitBcOnly = false;
        bool keep_ll = env_cfg.keep_ll;
        size_t jobs = env_cfg.jobs;
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--instrument-calls") == 0 ||
                std::strcmp(argv[i], "--record-stackframes") == 0 ||
                std::strcmp(argv[i], "--profile-functions") == 0 ||
                std::strcmp(argv[i], "--debug-trace") == 0) {
                instrumentCalls = true;
            } else if (std::strcmp(argv[i], "--no-instrument-calls") == 0 ||
                       std::strcmp(argv[i], "--no-record-stackframes") == 0 ||
                       std::strcmp(argv[i], "--no-profile-functions") == 0) {
                instrumentCalls = false;
            } else if (std::strcmp(argv[i], "--no-debug-info") == 0) {
                cfg.emit_debug_info = false;
            } else if (std::strcmp(argv[i], "--optimized") == 0 ||
                       std::strcmp(argv[i], "--release") == 0) {
                instrumentCalls = false;
                cfg.emit_debug_info = false;
            } else if ((std::strcmp(argv[i], "-j") == 0 || std::strcmp(argv[i], "--jobs") == 0) && i + 1 < argc) {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
                if (parsed >= 1) jobs = parsed;
            } else if (std::strncmp(argv[i], "-j", 2) == 0 && argv[i][2] >= '0' && argv[i][2] <= '9') {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[i] + 2, nullptr, 10));
                if (parsed >= 1) jobs = parsed;
            } else if (std::strcmp(argv[i], "--emit-ll-only") == 0) {
                emitLlOnly = true;
            } else if (std::strcmp(argv[i], "--emit-bc-only") == 0) {
                emitLlOnly = true;
                emitBcOnly = true;
            } else if (std::strcmp(argv[i], "--dump-ll") == 0) {
                keep_ll = true;
            } else if (std::strncmp(argv[i], "--jobs=", 7) == 0) {
                size_t parsed = static_cast<size_t>(std::strtoull(argv[i] + 7, nullptr, 10));
                if (parsed >= 1) jobs = parsed;
            } else if (std::strcmp(argv[i], "--output-prefix") == 0 && i + 1 < argc) {
                cfg.output_prefix = argv[++i];
            } else if (std::strncmp(argv[i], "--output-prefix=", 16) == 0) {
                cfg.output_prefix = argv[i] + 16;
            }
        }
        size_t chunk_mb = env_cfg.chunk_mb;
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

            auto compile_chunk = [&](const std::string &tag, const std::string &chunkUnopt,
                                     const std::string &chunkOpt, const std::string &chunkObj) -> int {
                LLVMMemoryBufferRef memBuf = nullptr;
                char *errMsg = nullptr;
                if (LLVMCreateMemoryBufferWithContentsOfFile(chunkUnopt.c_str(), &memBuf, &errMsg) != 0) {
                    fprintf(stderr, "Error reading %s: %s\n", chunkUnopt.c_str(), errMsg ? errMsg : "unknown");
                    return 1;
                }

                LLVMContextRef C = LLVMContextCreate();
                LLVMModuleRef M = nullptr;
                if (LLVMParseIRInContext(C, memBuf, &M, &errMsg) != 0) {
                    fprintf(stderr, "LLVM IR Parse Error (%s): %s\n", tag.c_str(), errMsg ? errMsg : "unknown");
                    LLVMContextDispose(C);
                    return 1;
                }
                DdkVulkanIcdLifterPlugin vk_lower_plugin(DdkVulkanIcdLifterPlugin::Options{});
                int crc = runLoweringAndCodegenOnModule(
                    M,
                    chunkObj.c_str(),
                    false,
                    true,
                    keep_ll ? chunkOpt.c_str() : nullptr,
                    false,
                    false,
                    externalLeafSafe.empty() ? nullptr : &externalLeafSafe,
                    &vk_lower_plugin);
                LLVMDisposeModule(M);
                LLVMContextDispose(C);
                return crc;
            };

            // Lift one slice of the closure and emit its chunks. Returns 0 on
            // success; produced .ll/.o paths are appended to ll_out/obj_out and
            // a compact stats line is written to stats_line.
            auto run_worker = [&](size_t wid, const std::vector<uint64_t> &slice,
                                  std::vector<std::string> &ll_out,
                                  std::vector<std::string> &obj_out,
                                  std::string &stats_line) -> int {
                AArch64ToLLVMIRLiftingPass lifter(loader, cfg, plt_index_map, instrumentCalls);
                const std::string tag_prefix = (nworkers > 1) ? ("w" + std::to_string(wid) + "_") : "";
                int wrc = 0;
                size_t worker_ir_bytes = 0;
                lifter.generateChunkedModulesRange(slice, chunk_limit_bytes, tag_prefix, wid == 0,
                    [&](const std::string &tag, const ultrs::llvm_ir::Module &mod, size_t funcs_done, size_t total_funcs) {
                        if (wrc != 0) return;
                        std::string chunkUnopt, chunkOpt, chunkObj;
                        chunk_paths(tag, chunkUnopt, chunkOpt, chunkObj);
                        // Stream the IR straight to disk instead of materializing
                        // a full std::string copy of the chunk in memory.
                        size_t irBytes = mod.serialize_to_file(chunkUnopt);
                        if (irBytes == 0) {
                            fprintf(stderr, "Error writing %s\n", chunkUnopt.c_str());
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
                            LLVMMemoryBufferRef memBuf = nullptr;
                            char *errMsg = nullptr;
                            if (LLVMCreateMemoryBufferWithContentsOfFile(chunkUnopt.c_str(), &memBuf, &errMsg) != 0) {
                                fprintf(stderr, "Error reading %s for bitcode: %s\n", chunkUnopt.c_str(), errMsg ? errMsg : "unknown");
                                if (errMsg) LLVMDisposeMessage(errMsg);
                                wrc = 1;
                                return;
                            }
                            LLVMContextRef C = LLVMContextCreate();
                            LLVMModuleRef M = nullptr;
                            if (LLVMParseIRInContext(C, memBuf, &M, &errMsg) != 0) {
                                fprintf(stderr, "LLVM IR Parse Error (%s): %s\n", tag.c_str(), errMsg ? errMsg : "unknown");
                                if (errMsg) LLVMDisposeMessage(errMsg);
                                LLVMContextDispose(C);
                                wrc = 1;
                                return;
                            }
                            int bwrc = LLVMWriteBitcodeToFile(M, chunkBc.c_str());
                            LLVMDisposeModule(M);
                            LLVMContextDispose(C);
                            if (bwrc != 0) {
                                fprintf(stderr, "Error writing bitcode %s\n", chunkBc.c_str());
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
                std::snprintf(sbuf, sizeof(sbuf), "%d %d %d %d %d %zu",
                              lifter.stats.total_instructions, lifter.stats.jump_tables_lowered,
                              lifter.stats.simd_ops_lifted, lifter.stats.crypto_sha1_lifted,
                              lifter.stats.atomic_ops_lifted, worker_ir_bytes);
                stats_line = sbuf;
                return wrc;
            };

            auto accumulate_stats = [&](const std::string &stats_line) {
                int ti = 0, jt = 0, so = 0, cs = 0, ao = 0;
                size_t tib = 0;
                if (std::sscanf(stats_line.c_str(), "%d %d %d %d %d %zu", &ti, &jt, &so, &cs, &ao, &tib) == 6) {
                    stat_total_instructions += ti;
                    stat_jump_tables += jt;
                    stat_simd_ops += so;
                    stat_crypto_sha1 += cs;
                    stat_atomics += ao;
                    total_ir_bytes += tib;
                }
            };

            if (nworkers == 1) {
                std::string stats_line;
                int wrc = run_worker(0, slices[0], emitted_ll_files, chunk_objs, stats_line);
                accumulate_stats(stats_line);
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
                        int wrc = run_worker(w, slices[w], ll_out, obj_out, stats_line);
                        std::string mfPath = outDir + "/" + cfg.prefix + "_worker_" + std::to_string(w) + ".manifest";
                        std::ofstream mf(mfPath);
                        mf << "#stats " << stats_line << "\n";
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
                        } else if (emitLlOnly) {
                            emitted_ll_files.push_back(line);
                        } else {
                            chunk_objs.push_back(line);
                        }
                    }
                    std::remove(mfPath.c_str());
                }
            }

            printf("  Lifted instructions : %d (%d PIC jump tables, %d SIMD ops, %d Crypto SHA-1 ops, %d Atomics, total_ir=%zu bytes across %zu chunks)\n",
                   stat_total_instructions, stat_jump_tables, stat_simd_ops,
                   stat_crypto_sha1, stat_atomics, total_ir_bytes,
                   emitLlOnly ? emitted_ll_files.size() : chunk_objs.size());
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
            fprintf(stderr, "ld -r failed with exit code %d\n", ld_rc);
            return 1;
        }
        for (const auto &co : chunk_objs) {
            std::remove(co.c_str());
        }
        return 0;
    }

    // Mode 2: Run Lowering & Codegen Passes on an existing .ll file
    if (argc < 3) {
        fprintf(stderr, "Usage:\n  %s --lift-so <libGLES_mali.so> <out_dir>\n  %s <input.ll> <output.o|output.ll> [--emit-llvm] [--no-o2]\n", argv[0], argv[0]);
        return 1;
    }
    const char *inPath = argv[1];
    const char *outPath = argv[2];
    bool emitLlvm = false;
    bool runO2 = true;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--emit-llvm") == 0) emitLlvm = true;
        else if (std::strcmp(argv[i], "--no-o2") == 0) runO2 = false;
    }

    LLVMContextRef C = LLVMContextCreate();
    LLVMMemoryBufferRef memBuf = nullptr;
    char *errMsg = nullptr;
    if (LLVMCreateMemoryBufferWithContentsOfFile(inPath, &memBuf, &errMsg) != 0) {
        fprintf(stderr, "Error reading %s: %s\n", inPath, errMsg ? errMsg : "unknown");
        return 1;
    }

    LLVMModuleRef M = nullptr;
    if (LLVMParseIRInContext(C, memBuf, &M, &errMsg) != 0) {
        fprintf(stderr, "LLVM IR Parse Error: %s\n", errMsg ? errMsg : "unknown");
        return 1;
    }

    int rc = runLoweringAndCodegenOnModule(M, outPath, emitLlvm, runO2, nullptr);
    LLVMDisposeModule(M);
    LLVMContextDispose(C);
    return rc;
}
