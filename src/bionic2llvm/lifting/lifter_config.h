#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "aarch64/aarch64_isa_common.hpp"

namespace mali_bionic {

struct LifterConfig {
    bool is_libcpp = false;
    std::string prefix = "aot";
    std::string plt_table_name = "g_aot_plt_table";
    uint64_t image_base = 0x400000000ULL;
    bool seed_all_dynsyms = false;
    std::string closure_mode = "minimal";
    int closure_depth = 2;
    std::string seed_file = "";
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
    return ultrs::aarch64_isa::decode_bit_masks_pair(sf, immN, imms, immr);
}

inline uint64_t expandAdvSimdImm(unsigned op, unsigned cmode, unsigned imm8) {
    return ultrs::aarch64_isa::simd_expand_imm(op, cmode, imm8);
}

inline uint32_t expandVfpFloat32Imm(unsigned imm8) {
    return static_cast<uint32_t>(ultrs::aarch64_isa::vfp_expand_imm(imm8, 32));
}

inline uint64_t expandVfpFloat64Imm(unsigned imm8) {
    return ultrs::aarch64_isa::vfp_expand_imm(imm8, 64);
}

} // namespace mali_bionic
