// Shared AArch64 ISA Bit-Decoding, Immediate Expansion & Atomic/SIMD Classifiers
// (src/bionic2llvm/aarch64/aarch64_isa_common.hpp)
//
// Shared across:
//   - `src/bionic2llvm/aarch64/aarch64_lifter.hpp` / `aarch64_lifter.cpp`
//   - `src/aot/src/mali_llvm_passes.cpp`
#pragma once

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

namespace mali_bionic::lifter::isa {

inline constexpr uint32_t bits(uint32_t w, unsigned lo, unsigned n) {
    return (w >> lo) & ((1u << n) - 1u);
}

inline constexpr int64_t sext(uint64_t v, unsigned n) {
    uint64_t sign_bit = 1ULL << (n - 1);
    return (v & sign_bit) ? static_cast<int64_t>(v - (1ULL << n)) : static_cast<int64_t>(v);
}

inline constexpr uint64_t ones(unsigned n) {
    return n >= 64 ? ~0ULL : ((1ULL << n) - 1ULL);
}

inline constexpr uint64_t ror_val(uint64_t v, unsigned r, unsigned size) {
    r %= size;
    if (!r) return v & ones(size);
    return ((v >> r) | (v << (size - r))) & ones(size);
}

inline constexpr uint64_t replicate_val(uint64_t v, unsigned esize, unsigned size) {
    uint64_t out = 0;
    for (unsigned i = 0; i < size; i += esize) out |= (v << i);
    return out;
}

inline bool decode_bit_masks(unsigned N, unsigned imms, unsigned immr, unsigned size, bool immediate,
                             uint64_t& wmask, uint64_t& tmask) {
    unsigned x = (N << 6) | (~imms & 0x3Fu);
    if (x == 0) return false;
    unsigned length = 31u - __builtin_clz(x);
    if (length < 1) return false;
    unsigned levels = (1u << length) - 1u;
    if (immediate && (imms & levels) == levels) return false;
    unsigned S = imms & levels;
    unsigned R = immr & levels;
    unsigned diff = (S - R) & 0x3Fu;
    unsigned esize = 1u << length;
    unsigned d = diff & levels;
    uint64_t welem = ones(S + 1);
    uint64_t telem = ones(d + 1);
    wmask = replicate_val(ror_val(welem, R, esize), esize, size);
    tmask = replicate_val(telem, esize, size);
    return true;
}

inline std::pair<uint64_t, uint64_t> decode_bit_masks_pair(unsigned sf, unsigned immN, unsigned imms, unsigned immr) {
    uint64_t wmask = 0, tmask = 0;
    decode_bit_masks(immN, imms, immr, sf ? 64u : 32u, false, wmask, tmask);
    return {wmask, tmask};
}

inline constexpr uint64_t vfp_expand_imm(uint32_t imm8, unsigned N) {
    unsigned E = (N == 32) ? 8 : 11;
    unsigned F = N - E - 1;
    uint64_t sign = (imm8 >> 7) & 1;
    uint64_t b6 = (imm8 >> 6) & 1;
    uint64_t exp = ((b6 ^ 1) << (E - 1)) | ((b6 ? ((1ULL << (E - 3)) - 1ULL) : 0ULL) << 2) | ((imm8 >> 4) & 3);
    uint64_t frac = static_cast<uint64_t>(imm8 & 15) << (F - 4);
    return (sign << (N - 1)) | (exp << F) | frac;
}

inline constexpr uint64_t simd_expand_imm(unsigned op, unsigned cmode, uint32_t imm8) {
    unsigned c = cmode >> 1;
    uint64_t u8 = imm8 & 0xFFu;
    if (c == 0) return (u8 << 32) | u8;
    if (c == 1) return ((u8 << 8) << 32) | (u8 << 8);
    if (c == 2) return ((u8 << 16) << 32) | (u8 << 16);
    if (c == 3) return ((u8 << 24) << 32) | (u8 << 24);
    if (c == 4) {
        uint64_t r = 0;
        for (unsigned s = 0; s < 64; s += 16) r |= (u8 << s);
        return r;
    }
    if (c == 5) {
        uint64_t r = 0;
        for (unsigned s = 0; s < 64; s += 16) r |= ((u8 << 8) << s);
        return r;
    }
    if (c == 6) {
        uint64_t v = !(cmode & 1) ? ((u8 << 8) | 0xFFULL) : ((u8 << 16) | 0xFFFFULL);
        return (v << 32) | v;
    }
    if (!(cmode & 1) && !op) {
        uint64_t r = 0;
        for (unsigned s = 0; s < 64; s += 8) r |= (u8 << s);
        return r;
    }
    if (!(cmode & 1) && op) {
        uint64_t r = 0;
        for (unsigned i = 0; i < 8; ++i) {
            if ((u8 >> i) & 1) r |= (0xFFULL << (8 * i));
        }
        return r;
    }
    if ((cmode & 1) && !op) {
        uint64_t v = vfp_expand_imm(imm8, 32);
        return (v << 32) | v;
    }
    return vfp_expand_imm(imm8, 64);
}

inline constexpr bool decode_imm5_lane(unsigned imm5, unsigned& sz, unsigned& idx) {
    for (unsigned s = 0; s < 4; ++s) {
        if (imm5 & (1u << s)) {
            sz = s;
            idx = imm5 >> (s + 1);
            return true;
        }
    }
    return false;
}

// ARMv8.1 LSE Compare-and-Swap (CAS, CASA, CASL, CASAL, CASB, CASH)
struct CasInsn {
    unsigned size = 0;
    bool L = false;
    bool o0 = false;
    unsigned rs = 0;
    unsigned rn = 0;
    unsigned rt = 0;
    const char* succ_ordering() const {
        return (L && o0) ? "seq_cst" : (L ? "acquire" : (o0 ? "release" : "monotonic"));
    }
    const char* fail_ordering() const {
        return L ? "acquire" : "monotonic";
    }
};

inline constexpr bool decode_cas(uint32_t w, CasInsn& out) {
    if ((w & 0x3FA07C00u) != 0x08A07C00u) return false;
    out.size = bits(w, 30, 2);
    out.L    = bits(w, 22, 1) != 0;
    out.rs   = bits(w, 16, 5);
    out.o0   = bits(w, 15, 1) != 0;
    out.rn   = bits(w, 5, 5);
    out.rt   = bits(w, 0, 5);
    return true;
}

// ARMv8.1 LSE Atomic memory operations (LDADD*, LDCLR*, LDEOR*, LDSET*, LDSMAX*, LDSMIN*, LDUMAX*, LDUMIN*, SWP*)
struct LseAtomicInsn {
    unsigned size = 0;
    bool V = false;
    bool A = false;
    bool R = false;
    unsigned rs = 0;
    unsigned opc = 0;
    unsigned rn = 0;
    unsigned rt = 0;
    const char* llvm_rmw_op = nullptr;
    bool invert_src = false;
};

inline constexpr bool decode_lse_atomic(uint32_t w, LseAtomicInsn& out) {
    if ((w & 0x3B200C00u) != 0x38200000u) return false;
    unsigned V = bits(w, 26, 1);
    if (V != 0) return false;
    unsigned o3 = bits(w, 15, 1);
    unsigned opc = bits(w, 12, 3);
    const char* rmw = nullptr;
    bool inv = false;
    if (o3 == 1 && opc == 0) {
        rmw = "xchg";
    } else if (o3 == 0) {
        switch (opc) {
            case 0: rmw = "add"; break;
            case 1: rmw = "and"; inv = true; break;
            case 2: rmw = "xor"; break;
            case 3: rmw = "or";  break;
            case 4: rmw = "max"; break;
            case 5: rmw = "min"; break;
            case 6: rmw = "umax"; break;
            case 7: rmw = "umin"; break;
            default: return false;
        }
    } else {
        return false;
    }
    out.size = bits(w, 30, 2);
    out.V = false;
    out.A = bits(w, 23, 1) != 0;
    out.R = bits(w, 22, 1) != 0;
    out.rs = bits(w, 16, 5);
    out.opc = (o3 << 3) | opc;
    out.rn = bits(w, 5, 5);
    out.rt = bits(w, 0, 5);
    out.llvm_rmw_op = rmw;
    out.invert_src = inv;
    return true;
}

// ARMv8.4 RCPC Unscaled Acquire/Release (STLUR, LDAPUR, LDAPURSW, etc.)
struct RcpcUnscaledInsn {
    unsigned size = 0;
    unsigned opc = 0;
    int64_t imm9 = 0;
    unsigned rn = 0;
    unsigned rt = 0;
};

inline constexpr bool decode_rcpc_unscaled(uint32_t w, RcpcUnscaledInsn& out) {
    if ((w & 0x3F200C00u) != 0x19000000u) return false;
    out.size = bits(w, 30, 2);
    out.opc  = bits(w, 22, 2);
    out.imm9 = sext(bits(w, 12, 9), 9);
    out.rn   = bits(w, 5, 5);
    out.rt   = bits(w, 0, 5);
    return true;
}

/// Lightweight, zero-allocation control-flow and PC-relative target decoder
/// shared by call-graph discovery, jump-table recovery, and MC decoding.
enum class ControlFlowHintKind : uint8_t {
    None = 0,
    BranchUncond,     // B imm26
    BranchLink,       // BL imm26
    BranchCond,       // B.cond imm19
    CompareBranch,    // CBZ / CBNZ imm19
    TestBranch,       // TBZ / TBNZ imm14
    IndirectBranch,   // BR Xn
    IndirectCall,     // BLR Xn
    Return,           // RET [Xn]
    Adr,              // ADR Xd, imm21
    Adrp,             // ADRP Xd, imm21<<12
};

struct ControlFlowHint {
    ControlFlowHintKind kind = ControlFlowHintKind::None;
    uint64_t target = 0;
    unsigned reg = 0;
    bool has_target = false;
};

inline constexpr ControlFlowHint decodeControlFlowHint(uint32_t w, uint64_t pc) {
    ControlFlowHint h{};
    // B (000101 imm26) / BL (100101 imm26)
    if ((w & 0x7C000000u) == 0x14000000u) {
        h.kind = ((w >> 31) != 0u) ? ControlFlowHintKind::BranchLink : ControlFlowHintKind::BranchUncond;
        h.target = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext(bits(w, 0, 26), 26) << 2));
        h.has_target = true;
        return h;
    }
    // B.cond (01010100 imm19 0 cond)
    if ((w & 0xFF000010u) == 0x54000000u) {
        h.kind = ControlFlowHintKind::BranchCond;
        h.target = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext(bits(w, 5, 19), 19) << 2));
        h.has_target = true;
        return h;
    }
    // CBZ / CBNZ (sf 011010 op imm19 rt)
    if ((w & 0x7E000000u) == 0x34000000u) {
        h.kind = ControlFlowHintKind::CompareBranch;
        h.reg = bits(w, 0, 5);
        h.target = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext(bits(w, 5, 19), 19) << 2));
        h.has_target = true;
        return h;
    }
    // TBZ / TBNZ (b5 011011 op b40 imm14 rt)
    if ((w & 0x7E000000u) == 0x36000000u) {
        h.kind = ControlFlowHintKind::TestBranch;
        h.reg = bits(w, 0, 5);
        h.target = static_cast<uint64_t>(static_cast<int64_t>(pc) + (sext(bits(w, 5, 14), 14) << 2));
        h.has_target = true;
        return h;
    }
    // BR / BLR / RET (1101011 00 op 11111 000000 rn 00000)
    if ((w & 0xFF9FFC1Fu) == 0xD61F0000u) {
        unsigned op = bits(w, 21, 2);
        h.reg = bits(w, 5, 5);
        if (op == 0u) h.kind = ControlFlowHintKind::IndirectBranch;
        else if (op == 1u) h.kind = ControlFlowHintKind::IndirectCall;
        else if (op == 2u) h.kind = ControlFlowHintKind::Return;
        return h;
    }
    // ADR / ADRP (op immlo 10000 immhi rd)
    if ((w & 0x1F000000u) == 0x10000000u) {
        bool is_adrp = ((w >> 31) != 0u);
        uint64_t imm21 = (static_cast<uint64_t>(bits(w, 5, 19)) << 2) | bits(w, 29, 2);
        int64_t simm = sext(imm21, 21);
        h.reg = bits(w, 0, 5);
        h.has_target = true;
        if (is_adrp) {
            h.kind = ControlFlowHintKind::Adrp;
            h.target = static_cast<uint64_t>(static_cast<int64_t>(pc & ~0xFFFULL) + (simm << 12));
        } else {
            h.kind = ControlFlowHintKind::Adr;
            h.target = static_cast<uint64_t>(static_cast<int64_t>(pc) + simm);
        }
        return h;
    }
    return h;
}

} // namespace mali_bionic::lifter::isa

namespace ultrs {
namespace aarch64_isa = ::mali_bionic::lifter::isa;
} // namespace ultrs
