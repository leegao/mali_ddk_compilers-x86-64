#pragma once

#include <cstdint>
#include "guest_memory_map.h"
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "aarch64/aarch64_isa_common.hpp"

namespace mali_bionic {

/// Unified configuration for AOT/JIT lifting, optimization passes, caching, and diagnostics.
/// All process environment variables are read exclusively in `fromEnvironment()` so cache
/// fingerprints stay consistent and unit tests remain hermetic.
struct LifterConfig {
    bool is_libcpp = false;
    std::string prefix = "aot";
    std::string output_prefix = "r54p3";
    std::string plt_table_name = "g_aot_plt_table";
    uint64_t image_base = mali_bionic::mem::kGuestDriverBase;
    bool seed_all_dynsyms = false;
    std::string closure_mode = "minimal";
    bool closure_mode_from_env = false;
    int full_closure_override = -1; // -1 unset, 0 false, 1 true
    int closure_depth = 2;
    bool closure_depth_from_env = false;
    std::string seed_file = "";
    int seed_depth = 0;
    std::string bootstrap_seeds_file = "";
    bool include_dispatch_table_roots = true;
    std::vector<std::string> extra_seed_symbols;
    std::vector<std::string> extra_wrapper_symbols;
    std::string ctx_malloc_probe_symbol;
    std::map<std::string, std::string> plt_symbol_overrides;
    std::string out_obj_name;
    bool is_jit_module = false;
    bool emit_debug_info = true;
    std::set<uint64_t> aot_known_funcs;

    // Codegen, optimization, and caching toggles (populated by fromEnvironment()).
    bool instrument_calls = true;
    size_t jobs = 1;
    size_t chunk_mb = 40;
    bool enable_chunk_cache = true;
    std::string chunk_cache_dir;
    bool keep_ll = false;
    bool full_o2 = false;
    bool jit_o1 = false;
    bool direct_llvm_lowering = false;
    bool disable_opt_passes = false;
    bool disable_nzcv_fusion = false;
    bool disable_lr_elision = false;
    bool disable_tail_call = false;

    // JIT runtime toggles.
    bool jit_no_cache = false;
    bool jit_log = false;
    bool icd_log = false;
    bool jit_spatial = false;
    bool jit_verbose = false;
    bool jit_keep_obj = false;

    static LifterConfig fromEnvironment() {
        LifterConfig c;
        auto envFlag1 = [](const char *name) -> bool {
            const char *v = std::getenv(name);
            return v && std::strcmp(v, "1") == 0;
        };
        auto envTruthy = [](const char *name) -> bool {
            const char *v = std::getenv(name);
            return v && v[0] != '\0' && std::strcmp(v, "0") != 0;
        };
        auto envFalsey = [](const char *name) -> bool {
            const char *v = std::getenv(name);
            return v && (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0);
        };

        if (const char *v = std::getenv("MALI_AOT_CLOSURE_MODE"); v && v[0] != '\0') {
            c.closure_mode = v;
            c.closure_mode_from_env = true;
        }
        if (const char *v = std::getenv("MALI_AOT_FULL_CLOSURE"); v && v[0] != '\0') {
            if (std::strcmp(v, "1") == 0) c.full_closure_override = 1;
            else if (std::strcmp(v, "0") == 0) c.full_closure_override = 0;
            if (!c.closure_mode_from_env) {
                if (c.full_closure_override == 1) {
                    c.closure_mode = "full";
                    c.closure_mode_from_env = true;
                } else if (c.full_closure_override == 0) {
                    c.closure_mode = "minimal";
                    c.closure_mode_from_env = true;
                }
            }
        }
        if (const char *v = std::getenv("MALI_AOT_CLOSURE_DEPTH"); v && v[0] != '\0') {
            c.closure_depth = std::atoi(v);
            c.closure_depth_from_env = true;
        }
        if (const char *v = std::getenv("MALI_AOT_SEED_FILE"); v && v[0] != '\0') {
            c.seed_file = v;
        }
        if (const char *v = std::getenv("MALI_AOT_SEED_DEPTH"); v && v[0] != '\0') {
            c.seed_depth = std::atoi(v);
        }
        if (const char *v = std::getenv("MALI_AOT_NO_CHUNK_CACHE")) {
            if (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0) {
                c.enable_chunk_cache = false;
            }
        }
        if (const char *v = std::getenv("MALI_AOT_CHUNK_CACHE_DIR"); v && v[0] != '\0') {
            c.chunk_cache_dir = v;
        }
        if (const char *v = std::getenv("MALI_AOT_JOBS"); v && v[0] != '\0') {
            size_t parsed = static_cast<size_t>(std::strtoull(v, nullptr, 10));
            if (parsed >= 1) c.jobs = parsed;
        }
        if (const char *v = std::getenv("MALI_AOT_CHUNK_MB"); v && v[0] != '\0') {
            c.chunk_mb = static_cast<size_t>(std::strtoull(v, nullptr, 10));
        }
        c.keep_ll = envFlag1("MALI_AOT_KEEP_LL");
        if (envFalsey("MALI_AOT_INSTRUMENT_CALLS")) {
            c.instrument_calls = false;
        }
        c.full_o2 = envFlag1("MALI_AOT_FULL_O2");
        c.jit_o1 = envFlag1("MALI_AOT_JIT_O1");
        c.disable_opt_passes = envFlag1("MALI_AOT_DISABLE_OPT_PASSES");
        c.disable_nzcv_fusion = envFlag1("MALI_AOT_DISABLE_NZCV_FUSION");
        c.disable_lr_elision = envFlag1("MALI_AOT_DISABLE_LR_ELISION");
        c.disable_tail_call = envFlag1("MALI_AOT_DISABLE_TAIL_CALL");

        c.jit_no_cache = envFlag1("MALI_AOT_JIT_NO_CACHE");
        c.jit_log = envTruthy("MALI_AOT_JIT_LOG");
        c.icd_log = envTruthy("MALI_AOT_ICD_LOG");
        c.jit_spatial = envFlag1("MALI_AOT_JIT_SPATIAL");
        c.jit_verbose = envTruthy("MALI_AOT_JIT_VERBOSE");
        c.jit_keep_obj = envFlag1("MALI_AOT_JIT_KEEP_OBJ");
        return c;
    }

    /// Computes a deterministic 64-bit FNV-1a fingerprint over every field that
    /// affects lifted IR or generated x86-64 machine code.
    uint64_t codegenCacheFingerprint() const {
        uint64_t h = 14695981039346656037ULL;
        auto mixByte = [&](uint8_t b) {
            h ^= b;
            h *= 1099511628211ULL;
        };
        auto mixU64 = [&](uint64_t v) {
            for (int i = 0; i < 8; ++i) mixByte(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
        };
        auto mixStr = [&](const std::string &s) {
            mixU64(s.size());
            for (unsigned char ch : s) mixByte(ch);
        };
        mixU64(0x763334ULL); // v34 ABI/codegen epoch
        mixByte(is_libcpp ? 1 : 0);
        mixStr(prefix);
        mixStr(plt_table_name);
        mixU64(image_base);
        mixByte(is_jit_module ? 1 : 0);
        mixByte(emit_debug_info ? 1 : 0);
        mixByte(instrument_calls ? 1 : 0);
        mixByte(full_o2 ? 1 : 0);
        mixByte(jit_o1 ? 1 : 0);
        mixByte(disable_opt_passes ? 1 : 0);
        mixByte(disable_nzcv_fusion ? 1 : 0);
        mixByte(disable_lr_elision ? 1 : 0);
        mixByte(disable_tail_call ? 1 : 0);
        return h;
    }
};

struct SectionInfo {
    uint64_t addr = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t entsize = 0;
};

struct DynSymEntry {
    std::string name;
    uint64_t value = 0;
    uint64_t size = 0;
    uint16_t shndx = 0;
};

struct PassStats {
    int pac_bti_stripped = 0;
    int retaa_lowered = 0;
    int sysreg_lowered = 0;
    int dc_zva_lowered = 0;
    int tlsdesc_lowered = 0;
    int bionic_plt_lowered = 0;
    int external_stubs_lowered = 0;
    int kbase_uapi_lowered = 0;
};

inline constexpr uint64_t HLE_MALLOC_MAGIC   = 0xF000FFF0ULL;
inline constexpr uint64_t HLE_TLSDESC_MAGIC  = 0xF000FFF4ULL;
inline constexpr uint64_t HLE_VK_FREE_MAGIC  = 0xF000FFF6ULL;
inline constexpr uint64_t HLE_FREE_MAGIC     = 0xF000FFF8ULL;
inline constexpr uint64_t HLE_VK_ALLOC_MAGIC = 0xF000FFFCULL;

inline bool isHotInlinePltSym(const std::string &sym) {
    return sym == "memcpy" || sym == "__memcpy_chk" ||
           sym == "memmove" || sym == "__memmove_chk" ||
           sym == "memset" || sym == "__memset_chk" ||
           sym == "strlen" || sym == "__strlen_chk" ||
           sym == "malloc" || sym == "calloc" || sym == "realloc" || sym == "free" ||
           sym == "_Znwm" || sym == "_ZnwmRKSt9nothrow_t" ||
           sym == "_Znam" || sym == "_ZnamRKSt9nothrow_t" ||
           sym == "_ZdlPv" || sym == "_ZdaPv" || sym == "_ZdlPvm" || sym == "_ZdaPvm" ||
           sym == "__cxa_guard_acquire" || sym == "__cxa_guard_release" || sym == "__cxa_guard_abort";
}

inline int64_t sext64(uint64_t val, unsigned bits) {
    uint64_t m = 1ULL << (bits - 1);
    val &= (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
    return static_cast<int64_t>((val ^ m) - m);
}

inline uint32_t readU32(const std::vector<uint8_t> &buf, uint64_t off) {
    uint32_t v = 0;
    std::memcpy(&v, &buf[off], sizeof(v));
    return v;
}

inline int32_t readS32(const std::vector<uint8_t> &buf, uint64_t off) {
    int32_t v = 0;
    std::memcpy(&v, &buf[off], sizeof(v));
    return v;
}

inline uint64_t readU64(const std::vector<uint8_t> &buf, uint64_t off) {
    uint64_t v = 0;
    std::memcpy(&v, &buf[off], sizeof(v));
    return v;
}

inline void writeU64(std::vector<uint8_t> &buf, uint64_t off, uint64_t val) {
    std::memcpy(&buf[off], &val, sizeof(val));
}

inline int64_t readSLEB128(const std::vector<uint8_t> &buf, size_t &pos) {
    int64_t res = 0;
    unsigned shift = 0;
    while (true) {
        uint8_t b = buf[pos++];
        res |= static_cast<int64_t>(b & 0x7f) << shift;
        shift += 7;
        if ((b & 0x80) == 0) {
            if (shift < 64 && (b & 0x40)) res |= -(1LL << shift);
            return res;
        }
    }
}

inline std::pair<uint64_t, uint64_t> decodeBitMasks(unsigned sf, unsigned immN, unsigned imms, unsigned immr) {
    return mali_bionic::lifter::isa::decode_bit_masks_pair(sf, immN, imms, immr);
}

inline uint64_t expandAdvSimdImm(unsigned op, unsigned cmode, unsigned imm8) {
    return mali_bionic::lifter::isa::simd_expand_imm(op, cmode, imm8);
}

inline uint32_t expandVfpFloat32Imm(unsigned imm8) {
    return static_cast<uint32_t>(mali_bionic::lifter::isa::vfp_expand_imm(imm8, 32));
}

inline uint64_t expandVfpFloat64Imm(unsigned imm8) {
    return mali_bionic::lifter::isa::vfp_expand_imm(imm8, 64);
}

} // namespace mali_bionic

