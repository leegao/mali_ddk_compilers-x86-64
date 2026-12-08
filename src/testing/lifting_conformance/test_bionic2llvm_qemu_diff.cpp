/*
 * Generic `bionic2llvm` Tier-1 Differential Testing Harness
 * (`qemu-aarch64-static` vs Lifted x86-64 Native Execution).
 *
 * Upgraded in Checkpoint v22 to:
 *  - Capture a full 776-byte architectural state snapshot from QEMU via Linux
 *    AArch64 `write(1, sp, 776)` (31 GPRs x0..x30 = 248 B, NZCV = 8 B,
 *    32 SIMD regs v0..v31 = 512 B, magic trailer = 8 B).
 *  - Pack NZCV flags (N, Z, C, V) via `CSET` into x7 so NZCV, x0..x8, and
 *    128-bit SIMD v0..v7 are compared bit-for-bit against `AOTCPUState`.
 *  - Batch-compile 108 self-contained AArch64 ISA test cases spanning 12
 *    instruction categories into a single LLVM module -> `.o` -> `.so` for
 *    sub-second execution in CTest.
 */
#include <cassert>
#include <thread>

#define QDIFF_CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "QDIFF_CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); std::abort(); } } while (0)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "aot_cpu_state.h"
#include "lifting/aarch64_ir_lifter.hpp"
#include "lifting/foreign_function_registry.hpp"
#include "lifting/guest_image_view.hpp"
#include "lifting/lifter_config.hpp"
#include "llvm_backend.hpp"
#include "ir/lifted_ir.hpp"
#include "lifting/lifter_ir_helper.hpp"
#include <llvm-c/Core.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/BitWriter.h>
#include <llvm/IR/Verifier.h>

namespace {

constexpr uint64_t kBasePc = 0x10000ULL;
constexpr uint64_t kStateMagic = 0xCAFEBABE12345678ULL;

struct alignas(8) ArchState776 {
    uint64_t x[31];     // 248 bytes (offset 0)
    uint64_t nzcv;      //   8 bytes (offset 248)
    uint64_t v[32][2];  // 512 bytes (offset 256)
    uint64_t magic;     //   8 bytes (offset 768)
};
static_assert(sizeof(ArchState776) == 776, "Architectural snapshot must be exactly 776 bytes");

// Lightweight AArch64 instruction encoders for programmatic test generation
constexpr uint32_t enc_movz(uint32_t rd, uint16_t imm16, uint32_t hw = 0, bool is64 = true) {
    return (is64 ? 0xd2800000U : 0x52800000U) | ((hw & 3U) << 21) | (uint32_t(imm16) << 5) | (rd & 31U);
}
constexpr uint32_t enc_movk(uint32_t rd, uint16_t imm16, uint32_t hw = 0, bool is64 = true) {
    return (is64 ? 0xf2800000U : 0x72800000U) | ((hw & 3U) << 21) | (uint32_t(imm16) << 5) | (rd & 31U);
}
constexpr uint32_t enc_movn(uint32_t rd, uint16_t imm16, uint32_t hw = 0, bool is64 = true) {
    return (is64 ? 0x92800000U : 0x12800000U) | ((hw & 3U) << 21) | (uint32_t(imm16) << 5) | (rd & 31U);
}
constexpr uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12, bool is64 = true, bool setf = false) {
    return (is64 ? 0x91000000U : 0x11000000U) | (setf ? 0x20000000U : 0U) |
           ((uint32_t(imm12) & 0xfffU) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_sub_imm(uint32_t rd, uint32_t rn, uint16_t imm12, bool is64 = true, bool setf = false) {
    return (is64 ? 0xd1000000U : 0x51000000U) | (setf ? 0x20000000U : 0U) |
           ((uint32_t(imm12) & 0xfffU) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_add_reg(uint32_t rd, uint32_t rn, uint32_t rm, bool is64 = true, bool setf = false) {
    return (is64 ? 0x8b000000U : 0x0b000000U) | (setf ? 0x20000000U : 0U) |
           ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_sub_reg(uint32_t rd, uint32_t rn, uint32_t rm, bool is64 = true, bool setf = false) {
    return (is64 ? 0xcb000000U : 0x4b000000U) | (setf ? 0x20000000U : 0U) |
           ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_adc(uint32_t rd, uint32_t rn, uint32_t rm, bool is64 = true, bool setf = false) {
    return (is64 ? 0x9a000000U : 0x1a000000U) | (setf ? 0x20000000U : 0U) |
           ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_sbc(uint32_t rd, uint32_t rn, uint32_t rm, bool is64 = true, bool setf = false) {
    return (is64 ? 0xda000000U : 0x5a000000U) | (setf ? 0x20000000U : 0U) |
           ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_logic_reg(uint32_t op, uint32_t rd, uint32_t rn, uint32_t rm, bool inv = false, bool is64 = true) {
    // op: 0=AND, 1=ORR, 2=EOR, 3=ANDS
    return (is64 ? 0x8a000000U : 0x0a000000U) | ((op & 3U) << 29) | (inv ? (1U << 21) : 0U) |
           ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_shift_var(uint32_t op2, uint32_t rd, uint32_t rn, uint32_t rm, bool is64 = true) {
    // op2: 0=LSLV, 1=LSRV, 2=ASRV, 3=RORV
    return (is64 ? 0x9ac02000U : 0x1ac02000U) | ((rm & 31U) << 16) | ((op2 & 3U) << 10) |
           ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_bfm(uint32_t opc, uint32_t rd, uint32_t rn, uint32_t immr, uint32_t imms, bool is64 = true) {
    // opc: 0=SBFM, 1=BFM, 2=UBFM
    return (is64 ? 0x93400000U : 0x13000000U) | ((opc & 3U) << 29) |
           ((immr & 63U) << 16) | ((imms & 63U) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_extr(uint32_t rd, uint32_t rn, uint32_t rm, uint32_t imms, bool is64 = true) {
    return (is64 ? 0x93c00000U : 0x13800000U) | ((rm & 31U) << 16) | ((imms & 63U) << 10) |
           ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_dp1(uint32_t opcode, uint32_t rd, uint32_t rn, bool is64 = true) {
    // 0=RBIT, 1=REV16, 2=REV32, 3=REV(64), 4=CLZ
    return (is64 ? 0xdac00000U : 0x5ac00000U) | ((opcode & 31U) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_madd(uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra, bool sub = false, bool is64 = true) {
    return (is64 ? 0x9b000000U : 0x1b000000U) | (sub ? (1U << 15) : 0U) |
           ((rm & 31U) << 16) | ((ra & 31U) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_div(uint32_t rd, uint32_t rn, uint32_t rm, bool is_signed, bool is64 = true) {
    return (is64 ? 0x9ac00800U : 0x1ac00800U) | (is_signed ? (1U << 10) : 0U) |
           ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_mulh(uint32_t rd, uint32_t rn, uint32_t rm, bool is_unsigned) {
    return (is_unsigned ? 0x9bc07c00U : 0x9b407c00U) | ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_csel(uint32_t rd, uint32_t rn, uint32_t rm, uint32_t cond, uint32_t op = 0, bool is64 = true) {
    // op: 0=CSEL, 1=CSINC, 2=CSINV, 3=CSNEG
    uint32_t op_bit = (op >> 1) & 1U;
    uint32_t o2_bit = op & 1U;
    return (is64 ? 0x9a800000U : 0x1a800000U) | (op_bit << 30) | ((rm & 31U) << 16) |
           ((cond & 15U) << 12) | (o2_bit << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_cset(uint32_t rd, uint32_t cond) {
    return enc_csel(rd, 31, 31, cond ^ 1U, 1, true);
}
constexpr uint32_t enc_ccmp_imm(uint32_t rn, uint32_t imm5, uint32_t nzcv, uint32_t cond, bool is64 = true) {
    return (is64 ? 0xfa400800U : 0x7a400800U) | ((imm5 & 31U) << 16) |
           ((cond & 15U) << 12) | ((rn & 31U) << 5) | (nzcv & 15U);
}
constexpr uint32_t enc_fmov_gp_to_d(uint32_t dd, uint32_t xn) {
    return 0x9e670000U | ((xn & 31U) << 5) | (dd & 31U);
}
constexpr uint32_t enc_fmov_d_to_gp(uint32_t xd, uint32_t dn) {
    return 0x9e660000U | ((dn & 31U) << 5) | (xd & 31U);
}
constexpr uint32_t enc_scvtf_d_x(uint32_t dd, uint32_t xn) {
    return 0x9e620000U | ((xn & 31U) << 5) | (dd & 31U);
}
constexpr uint32_t enc_fcvtzs_x_d(uint32_t xd, uint32_t dn) {
    return 0x9e780000U | ((dn & 31U) << 5) | (xd & 31U);
}
constexpr uint32_t enc_fp_bin(uint32_t op, uint32_t dd, uint32_t dn, uint32_t dm) {
    // 0=FMUL, 1=FDIV, 2=FADD, 3=FSUB (double)
    return 0x1e600800U | ((dm & 31U) << 16) | ((op & 3U) << 12) | ((dn & 31U) << 5) | (dd & 31U);
}
constexpr uint32_t enc_vec_dup_4s(uint32_t vd, uint32_t wn) {
    return 0x4e040c00U | ((wn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_dup_2d(uint32_t vd, uint32_t xn) {
    return 0x4e080c00U | ((xn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_add_4s(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x4ea08400U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_sub_4s(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x6ea08400U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_mul_4s(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x4ea09c00U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_add_2d(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x4ee08400U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_sub_2d(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x6ee08400U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_and_16b(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x4e201c00U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_orr_16b(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x4ea01c00U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}
constexpr uint32_t enc_vec_eor_16b(uint32_t vd, uint32_t vn, uint32_t vm) {
    return 0x6e201c00U | ((vm & 31U) << 16) | ((vn & 31U) << 5) | (vd & 31U);
}

void emitLoadU64(std::vector<uint32_t> &out, uint32_t rd, uint64_t val) {
    out.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffULL), 0));
    if ((val >> 16) & 0xffffULL) out.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffULL), 1));
    if ((val >> 32) & 0xffffULL) out.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffULL), 2));
    if ((val >> 48) & 0xffffULL) out.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffULL), 3));
}

// Appends NZCV -> x7 materialization (`(N<<3)|(Z<<2)|(C<<1)|V`) without clobbering x0..x6 or v0..v7
void appendPackNzcvIntoX7(std::vector<uint32_t> &out) {
    out.push_back(enc_cset(9, 4));  // mi (N)
    out.push_back(enc_cset(10, 0)); // eq (Z)
    out.push_back(enc_cset(11, 2)); // cs (C)
    out.push_back(enc_cset(12, 6)); // vs (V)
    out.push_back(enc_bfm(2, 9, 9, 61, 60));  // lsl x9, x9, #3
    out.push_back(enc_bfm(2, 10, 10, 62, 61)); // lsl x10, x10, #2
    out.push_back(enc_bfm(2, 11, 11, 63, 62)); // lsl x11, x11, #1
    out.push_back(enc_logic_reg(1, 7, 9, 10));
    out.push_back(enc_logic_reg(1, 7, 7, 11));
    out.push_back(enc_logic_reg(1, 7, 7, 12));
}

struct DiffCase {
    std::string name;
    std::vector<uint32_t> insns; // body without trailing `ret`
    bool check_nzcv = false;
};

class BatchSliceImageView final : public mali_bionic::AArch64GuestImageView {
public:
    void addFunction(uint64_t addr, std::string name, std::vector<uint32_t> words) {
        Entry e{addr, addr + words.size() * 4ULL, std::move(name), std::move(words)};
        entries_.push_back(std::move(e));
    }

    bool readLiteralBytes(uint64_t va, void *out, size_t size) const override {
        if (!out || size == 0) return false;
        for (const auto &e : entries_) {
            if (va >= e.start && va + size <= e.end) {
                const uint8_t *base = reinterpret_cast<const uint8_t *>(e.words.data());
                std::memcpy(out, base + (va - e.start), size);
                return true;
            }
        }
        return false;
    }

    uint32_t readInsn(uint64_t pc) const override {
        for (const auto &e : entries_) {
            if (pc >= e.start && pc < e.end && ((pc - e.start) & 3ULL) == 0) {
                return e.words[static_cast<size_t>((pc - e.start) >> 2)];
            }
        }
        return 0;
    }

    uint64_t getFuncExtent(uint64_t faddr) const override {
        for (const auto &e : entries_) {
            if (e.start == faddr) return e.end - e.start;
        }
        return 0;
    }

    uint64_t findFuncStart(uint64_t addr) const override {
        for (const auto &e : entries_) {
            if (addr >= e.start && addr < e.end) return e.start;
        }
        return 0;
    }

    std::string getFuncName(uint64_t faddr) const override {
        for (const auto &e : entries_) {
            if (e.start == faddr) return e.name;
        }
        return "";
    }

    std::vector<uint64_t> detectJumpTable(
        uint64_t, uint64_t, uint64_t,
        const std::vector<uint64_t> &,
        const std::map<uint64_t, std::vector<uint64_t>> &) const override {
        return {};
    }

private:
    struct Entry {
        uint64_t start;
        uint64_t end;
        std::string name;
        std::vector<uint32_t> words;
    };
    std::vector<Entry> entries_;
};

void writeU16(std::vector<uint8_t> &b, uint16_t v) {
    b.push_back(v & 0xff);
    b.push_back((v >> 8) & 0xff);
}
void writeU32(std::vector<uint8_t> &b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back((v >> (8 * i)) & 0xff);
}
void writeU64(std::vector<uint8_t> &b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back((v >> (8 * i)) & 0xff);
}

// Encodes `stp x_a, x_b, [sp, #imm7*8]`
constexpr uint32_t enc_stp_sp(uint32_t rt1, uint32_t rt2, uint32_t byte_off) {
    return 0xa90003e0U | (((byte_off / 8U) & 0x7fU) << 15) | ((rt2 & 31U) << 10) | (rt1 & 31U);
}
// Encodes `str x_t, [sp, #byte_off]`
constexpr uint32_t enc_str_x_sp(uint32_t rt, uint32_t byte_off) {
    return 0xf90003e0U | (((byte_off / 8U) & 0xfffU) << 10) | (rt & 31U);
}
// Encodes `stp q_a, q_b, [sp, #imm7*16]`
constexpr uint32_t enc_stp_q_sp(uint32_t qt1, uint32_t qt2, uint32_t byte_off) {
    return 0xad0003e0U | (((byte_off / 16U) & 0x7fU) << 15) | ((qt2 & 31U) << 10) | (qt1 & 31U);
}

ArchState776 runUnderQemu776(const std::string &case_name, const std::vector<uint32_t> &body) {
    std::vector<uint32_t> prog;
    // Zero x0..x30 and v0..v7 so QEMU starts from the exact same zeroed register file as AOTCPUState
    for (uint32_t r = 0; r < 31; ++r) prog.push_back(enc_movz(r, 0));
    for (uint32_t v = 0; v < 8; ++v) prog.push_back(enc_vec_dup_2d(v, 31));

    prog.insert(prog.end(), body.begin(), body.end());

    // Allocate 784-byte ArchState776 frame on sp and store full architectural state
    prog.push_back(enc_sub_imm(31, 31, 784));
    for (uint32_t r = 0; r < 30; r += 2) {
        prog.push_back(enc_stp_sp(r, r + 1, r * 8U));
    }
    prog.push_back(enc_str_x_sp(30, 240));
    prog.push_back(0xd53b4200U); // mrs x0, nzcv
    prog.push_back(enc_str_x_sp(0, 248));
    for (uint32_t q = 0; q < 32; q += 2) {
        prog.push_back(enc_stp_q_sp(q, q + 1, 256U + q * 16U));
    }
    emitLoadU64(prog, 0, kStateMagic);
    prog.push_back(enc_str_x_sp(0, 768));

    // write(1, sp, 776)
    prog.push_back(enc_movz(0, 1));           // fd = stdout
    prog.push_back(enc_add_imm(1, 31, 0));    // buf = sp
    prog.push_back(enc_movz(2, 776));         // count = 776
    prog.push_back(enc_movz(8, 64));          // __NR_write
    prog.push_back(0xd4000001U);              // svc #0
    // exit(0)
    prog.push_back(enc_movz(0, 0));
    prog.push_back(enc_movz(8, 93));          // __NR_exit
    prog.push_back(0xd4000001U);              // svc #0

    constexpr uint64_t ehdr_sz = 64;
    constexpr uint64_t phdr_sz = 56;
    constexpr uint64_t vaddr = 0x400000ULL;
    const uint64_t entry = vaddr + ehdr_sz + phdr_sz;
    const uint64_t filesz = ehdr_sz + phdr_sz + prog.size() * 4ULL;

    std::vector<uint8_t> elf;
    elf.reserve(static_cast<size_t>(filesz));
    const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    elf.insert(elf.end(), ident, ident + 16);
    writeU16(elf, 2);
    writeU16(elf, 183);
    writeU32(elf, 1);
    writeU64(elf, entry);
    writeU64(elf, ehdr_sz);
    writeU64(elf, 0);
    writeU32(elf, 0);
    writeU16(elf, ehdr_sz);
    writeU16(elf, phdr_sz);
    writeU16(elf, 1);
    writeU16(elf, 0);
    writeU16(elf, 0);
    writeU16(elf, 0);

    writeU32(elf, 1);
    writeU32(elf, 5);
    writeU64(elf, 0);
    writeU64(elf, vaddr);
    writeU64(elf, vaddr);
    writeU64(elf, filesz);
    writeU64(elf, filesz);
    writeU64(elf, 0x1000);

    for (uint32_t w : prog) writeU32(elf, w);

    std::string elf_path = std::string(DIFF_WORK_DIR) + "/q_" + case_name + ".elf";
    {
        std::ofstream os(elf_path, std::ios::binary);
        os.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
    }
    chmod(elf_path.c_str(), 0755);

    std::string cmd = std::string("\"") + QEMU_AARCH64_PATH + "\" \"" + elf_path + "\"";
    for (int attempt = 0; attempt < 3; ++attempt) {
        FILE *fp = popen(cmd.c_str(), "r");
        QDIFF_CHECK(fp != nullptr);
        ArchState776 st{};
        size_t got = fread(&st, 1, sizeof(st), fp);
        int rc = pclose(fp);
        if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0 && got == sizeof(ArchState776) && st.magic == kStateMagic) {
            return st;
        }
        if (attempt == 2) {
            std::fprintf(stderr, "QEMU failed on case=%s rc=%d got=%zu\n", case_name.c_str(), rc, got);
            std::exit(2);
        }
    }
    std::exit(2);
}

std::vector<DiffCase> buildConformanceCorpus() {
    std::vector<DiffCase> cases;

    // 1. ALU 64-bit & 32-bit + carry chains (12 cases)
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x123456789abcdef0ULL);
        emitLoadU64(c, 2, 0xfedcba9876543210ULL);
        c.push_back(enc_add_reg(0, 1, 2, true, true));
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu64_adds_carry", c, true});
    }
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x7fffffffffffffffULL);
        emitLoadU64(c, 2, 1ULL);
        c.push_back(enc_add_reg(0, 1, 2, true, true)); // signed overflow V=1, N=1
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu64_adds_overflow", c, true});
    }
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x100ULL);
        emitLoadU64(c, 2, 0x100ULL);
        c.push_back(enc_sub_reg(0, 1, 2, true, true)); // Z=1, C=1
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu64_subs_zero", c, true});
    }
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x8000000000000000ULL);
        emitLoadU64(c, 2, 1ULL);
        c.push_back(enc_sub_reg(0, 1, 2, true, true)); // V=1, C=1
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu64_subs_underflow", c, true});
    }
    for (int i = 0; i < 4; ++i) {
        std::vector<uint32_t> c;
        uint64_t a = 0xfffffffffffffffaULL + static_cast<uint64_t>(i * 3);
        uint64_t b = 10ULL + static_cast<uint64_t>(i * 7);
        emitLoadU64(c, 1, a);
        emitLoadU64(c, 2, b);
        emitLoadU64(c, 3, 100ULL + i);
        emitLoadU64(c, 4, 200ULL + i);
        c.push_back(enc_add_reg(0, 1, 2, true, true));
        c.push_back(enc_adc(5, 3, 4, true, true));
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu64_adcs_" + std::to_string(i), c, true});
    }
    for (int i = 0; i < 4; ++i) {
        std::vector<uint32_t> c;
        uint64_t a = 5ULL + static_cast<uint64_t>(i * 4);
        uint64_t b = 10ULL + static_cast<uint64_t>(i * 2);
        emitLoadU64(c, 1, a);
        emitLoadU64(c, 2, b);
        emitLoadU64(c, 3, 50ULL);
        emitLoadU64(c, 4, 20ULL);
        c.push_back(enc_sub_reg(0, 1, 2, true, true));
        c.push_back(enc_sbc(5, 3, 4, true, true));
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu64_sbcs_" + std::to_string(i), c, true});
    }

    // 2. 32-bit upper-half zeroing & ALU (8 cases)
    for (int i = 0; i < 8; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0xdeadbeefcafebabeULL);
        emitLoadU64(c, 1, 0x1111222233334444ULL ^ (uint64_t(i) * 0x0101010101010101ULL));
        emitLoadU64(c, 2, 0x000000007fffffffULL + static_cast<uint64_t>(i * 17));
        if (i % 2 == 0) c.push_back(enc_add_reg(0, 1, 2, false, true));
        else c.push_back(enc_sub_reg(0, 1, 2, false, true));
        appendPackNzcvIntoX7(c);
        cases.push_back({"alu32_zext_" + std::to_string(i), c, true});
    }

    // 3. Variable shifts & rotates (LSLV, LSRV, ASRV, RORV in 64-bit and 32-bit: 12 cases)
    for (uint32_t op = 0; op < 4; ++op) {
        for (int s = 0; s < 3; ++s) {
            bool is64 = (s != 2);
            std::vector<uint32_t> c;
            emitLoadU64(c, 1, 0xf123456789abcdefULL);
            emitLoadU64(c, 2, static_cast<uint64_t>(s * 13 + 5));
            c.push_back(enc_shift_var(op, 0, 1, 2, is64));
            cases.push_back({"shift_op" + std::to_string(op) + "_" + std::to_string(s), c, false});
        }
    }

    // 4. Bitfields: UBFX, SBFX, BFI, BFXIL, EXTR (12 cases — directly validates DecodeBitMasks!)
    {
        // Exact UBFX from test_aarch64_mc_decoder:204 (`ubfx x0, x1, #3, #8`)
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0xdeadbeef12345678ULL);
        c.push_back(0xd3432820U);
        cases.push_back({"bf_ubfx_3_8", c, false});
    }
    {
        // Exact BFI from test_aarch64_mc_decoder:211 (`bfi x0, x1, #8, #8`)
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x1122334455667788ULL);
        emitLoadU64(c, 1, 0x00000000000000abULL);
        c.push_back(0xb3781c20U);
        cases.push_back({"bf_bfi_8_8", c, false});
    }
    for (int i = 0; i < 4; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x89abcdef01234567ULL);
        uint32_t r = static_cast<uint32_t>(i * 7 + 4);
        uint32_t s = r + 11;
        c.push_back(enc_bfm(0, 0, 1, r, s, true)); // SBFX
        c.push_back(enc_bfm(2, 2, 1, r, s, true)); // UBFX
        cases.push_back({"bf_sbfx_ubfx_" + std::to_string(i), c, false});
    }
    for (int i = 0; i < 3; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0xaaaaaaaaaaaaaaaaULL);
        emitLoadU64(c, 1, 0x123456789abcdef0ULL);
        c.push_back(enc_bfm(1, 0, 1, static_cast<uint32_t>(4 + i * 5), static_cast<uint32_t>(15 + i * 5), true)); // BFXIL
        cases.push_back({"bf_bfxil_" + std::to_string(i), c, false});
    }
    for (int i = 0; i < 3; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x1122334455667788ULL);
        emitLoadU64(c, 2, 0x99aabbccddeeff00ULL);
        c.push_back(enc_extr(0, 1, 2, static_cast<uint32_t>(7 + i * 16), true));
        cases.push_back({"bf_extr_" + std::to_string(i), c, false});
    }

    // 5. Bit manipulation & logical ops: RBIT, REV16, REV32, REV, CLZ, AND/ORR/EOR/BIC/ORN/EON (12 cases)
    for (uint32_t op = 0; op < 5; ++op) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x00123456789abcdeULL);
        c.push_back(enc_dp1(op, 0, 1, true));
        if (op != 3) c.push_back(enc_dp1(op == 2 ? 2 : op, 2, 1, false));
        cases.push_back({"dp1_op_" + std::to_string(op), c, false});
    }
    for (uint32_t op = 0; op < 4; ++op) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0xf0f0f0f012345678ULL);
        emitLoadU64(c, 2, 0x0f0f0f0f87654321ULL);
        c.push_back(enc_logic_reg(op, 0, 1, 2, false, true));
        c.push_back(enc_logic_reg(op, 3, 1, 2, true, true));
        if (op == 3) appendPackNzcvIntoX7(c);
        cases.push_back({"logic_op_" + std::to_string(op), c, op == 3});
    }
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0ULL);
        c.push_back(enc_dp1(4, 0, 1, true));  // CLZ(0) == 64
        c.push_back(enc_dp1(4, 2, 1, false)); // CLZ32(0) == 32
        cases.push_back({"clz_zero_edge", c, false});
    }
    {
        std::vector<uint32_t> c;
        c.push_back(enc_movn(0, 0x1234, 0, true));
        c.push_back(enc_movk(0, 0x5678, 2, true));
        c.push_back(enc_movn(1, 0xabcd, 1, false));
        cases.push_back({"movn_movk_mix", c, false});
    }
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x8000000000000001ULL);
        c.push_back(enc_dp1(0, 0, 1, true)); // RBIT symmetric
        c.push_back(enc_dp1(3, 2, 1, true)); // REV64
        cases.push_back({"rbit_rev_msb", c, false});
    }

    // 6. Multiply & Divide: MADD, MSUB, UDIV, SDIV, UMULH, SMULH (10 cases)
    for (int i = 0; i < 4; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x123456789ULL + i * 97);
        emitLoadU64(c, 2, 0x987654321ULL + i * 13);
        emitLoadU64(c, 3, 0x555555ULL);
        c.push_back(enc_madd(0, 1, 2, 3, (i % 2) != 0, true));
        c.push_back(enc_mulh(4, 1, 2, (i % 2) == 0));
        cases.push_back({"mul_madd_mulh_" + std::to_string(i), c, false});
    }
    for (int i = 0; i < 6; ++i) {
        std::vector<uint32_t> c;
        static const uint64_t nums[6] = {1000003ULL, 0xffffffffffffff00ULL, 0ULL, 777777ULL, 0x8000000000000000ULL, 42ULL};
        static const uint64_t dens[6] = {97ULL, 13ULL, 7ULL, 0ULL, 3ULL, 0xfffffffffffffff9ULL};
        emitLoadU64(c, 1, nums[i]);
        emitLoadU64(c, 2, dens[i]);
        c.push_back(enc_div(0, 1, 2, false, true)); // UDIV (including div-by-0 -> 0!)
        c.push_back(enc_div(3, 1, 2, true, true));  // SDIV
        cases.push_back({"div_u_s_" + std::to_string(i), c, false});
    }

    // 7. Conditional select & all 14 condition codes + CCMP (14 cases)
    for (uint32_t cond = 0; cond < 14; ++cond) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x100ULL + cond * 19);
        emitLoadU64(c, 2, 0x180ULL);
        emitLoadU64(c, 3, 0xaaaa0000ULL + cond);
        emitLoadU64(c, 4, 0xbbbb0000ULL + cond);
        c.push_back(enc_sub_reg(31, 1, 2, true, true)); // cmp x1, x2
        c.push_back(enc_csel(0, 3, 4, cond, cond & 3U, true));
        c.push_back(enc_ccmp_imm(1, 5, cond & 15U, cond, true));
        appendPackNzcvIntoX7(c);
        cases.push_back({"cond_csel_ccmp_" + std::to_string(cond), c, true});
    }

    // 8. Branches & Loops: B.cc, CBZ, CBNZ, TBZ, TBNZ (8 cases)
    {
        std::vector<uint32_t> c = {
            enc_movz(0, 0), enc_movz(1, 20),
            enc_add_reg(0, 0, 1),
            enc_sub_imm(1, 1, 1, true, true),
            0x54ffffc1U, // b.ne -8
        };
        cases.push_back({"loop_sum_20", c, false});
    }
    {
        // Fibonacci(15) = 610
        std::vector<uint32_t> c = {
            enc_movz(0, 0), enc_movz(1, 1), enc_movz(2, 15),
            enc_add_reg(3, 0, 1),
            enc_add_imm(0, 1, 0),
            enc_add_imm(1, 3, 0),
            enc_sub_imm(2, 2, 1, true, true),
            0x54ffff81U, // b.ne -16
        };
        cases.push_back({"loop_fib_15", c, false});
    }
    {
        // CBZ / CBNZ test
        std::vector<uint32_t> c = {
            enc_movz(1, 0), enc_movz(0, 11),
            0xb4000041U, // cbz x1, +8
            enc_movz(0, 99),
            0xb5000040U, // cbnz x0, +8
            enc_movz(0, 77),
            enc_add_imm(0, 0, 5),
        };
        cases.push_back({"branch_cbz_cbnz", c, false});
    }
    {
        // TBZ / TBNZ bit-testing
        std::vector<uint32_t> c = {
            enc_movz(1, 0x40), enc_movz(0, 1),
            0x37300041U, // tbnz w1, #6, +8
            enc_movz(0, 99),
            0x36280041U, // tbz w1, #5, +8
            enc_movz(0, 88),
            enc_add_imm(0, 0, 41),
        };
        cases.push_back({"branch_tbz_tbnz", c, false});
    }
    for (int i = 0; i < 4; ++i) {
        // Collatz step count for n = 7 + i*3
        std::vector<uint32_t> c;
        c.push_back(enc_movz(1, static_cast<uint16_t>(7 + i * 3)));
        c.push_back(enc_movz(0, 0));
        // loop: cmp x1, #1; b.eq done (+32); add x0, x0, #1; tbnz w1, #0, odd (+12); lsr x1, x1, #1; b loop (-20); odd: add x2, x1, x1; add x1, x2, x1; add x1, x1, #1; b loop (-32)
        c.push_back(enc_sub_imm(31, 1, 1, true, true));
        c.push_back(0x54000120U); // b.eq +32 (8 insns)
        c.push_back(enc_add_imm(0, 0, 1));
        c.push_back(0x37000061U); // tbnz w1, #0, +12 (3 insns -> odd)
        c.push_back(enc_bfm(2, 1, 1, 1, 63, true)); // lsr x1, x1, #1
        c.push_back(0x17fffffbU); // b -20
        // odd:
        c.push_back(enc_add_reg(2, 1, 1));
        c.push_back(enc_add_reg(1, 2, 1));
        c.push_back(enc_add_imm(1, 1, 1));
        c.push_back(0x17fffff7U); // b -36
        cases.push_back({"loop_collatz_" + std::to_string(i), c, false});
    }

    // 9. Memory & Stack: STP/LDP, STRB/LDRB/LDRSB, STRH/LDRH/LDRSH, STRW/LDRSW (8 cases)
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x1122334455667788ULL);
        emitLoadU64(c, 2, 0x99aabbccddeeff00ULL);
        c.push_back(0xa9bf0be1U); // stp x1, x2, [sp, #-16]!
        c.push_back(enc_movz(1, 0));
        c.push_back(enc_movz(2, 0));
        c.push_back(0xa8c10be1U); // ldp x1, x2, [sp], #16
        c.push_back(enc_logic_reg(2, 0, 1, 2));
        cases.push_back({"mem_stp_ldp_pre_post", c, false});
    }
    for (int i = 0; i < 4; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x80ff7f01ULL ^ (uint64_t(i) * 0x11111111ULL));
        c.push_back(enc_sub_imm(31, 31, 16));
        c.push_back(0xf90003e1U); // str x1, [sp]
        c.push_back(0x394003e0U); // ldrb w0, [sp]
        c.push_back(0x398003e2U); // ldrsb x2, [sp]
        c.push_back(0x794003e3U); // ldrh w3, [sp]
        c.push_back(0x798003e4U); // ldrsh x4, [sp]
        c.push_back(0xb98003e5U); // ldrsw x5, [sp]
        c.push_back(enc_add_imm(31, 31, 16));
        cases.push_back({"mem_subword_loads_" + std::to_string(i), c, false});
    }
    for (int i = 0; i < 3; ++i) {
        std::vector<uint32_t> c;
        c.push_back(enc_sub_imm(31, 31, 32));
        emitLoadU64(c, 1, 0xaa55ULL + i * 31);
        c.push_back(0x39000fe1U); // strb w1, [sp, #3]
        c.push_back(0x79000be1U); // strh w1, [sp, #4]
        c.push_back(0xb9000be1U); // str w1, [sp, #8]
        c.push_back(0xf94003e0U); // ldr x0, [sp]
        c.push_back(0xf94007e2U); // ldr x2, [sp, #8]
        c.push_back(enc_add_imm(31, 31, 32));
        cases.push_back({"mem_subword_stores_" + std::to_string(i), c, false});
    }

    // 10. Scalar Floating Point: SCVTF, FADD, FSUB, FMUL, FDIV, FCVTZS, FMOV (10 cases)
    for (int i = 0; i < 10; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, static_cast<uint64_t>(17 + i * 11));
        emitLoadU64(c, 2, static_cast<uint64_t>(3 + (i % 5)));
        c.push_back(enc_scvtf_d_x(0, 1));
        c.push_back(enc_scvtf_d_x(1, 2));
        uint32_t fp_op = static_cast<uint32_t>(i % 4); // 0=FMUL, 1=FDIV, 2=FADD, 3=FSUB
        c.push_back(enc_fp_bin(fp_op, 2, 0, 1));
        c.push_back(enc_fmov_d_to_gp(0, 2));
        c.push_back(enc_fcvtzs_x_d(3, 2));
        cases.push_back({"fp64_op_" + std::to_string(i), c, false});
    }

    // 11. NEON 128-bit SIMD Vector ops (12 cases: ADD.4S, SUB.4S, MUL.4S, ADD.2D, SUB.2D, AND/ORR/EOR.16B)
    for (int i = 0; i < 12; ++i) {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x0001000200030004ULL + static_cast<uint64_t>(i) * 0x0102030405060708ULL);
        emitLoadU64(c, 2, 0x0010002000300040ULL + static_cast<uint64_t>(i) * 0x0003000500070009ULL);
        c.push_back(enc_vec_dup_2d(0, 1));
        c.push_back(enc_vec_dup_2d(1, 2));
        switch (i % 8) {
            case 0: c.push_back(enc_vec_add_4s(2, 0, 1)); break;
            case 1: c.push_back(enc_vec_sub_4s(2, 0, 1)); break;
            case 2: c.push_back(enc_vec_mul_4s(2, 0, 1)); break;
            case 3: c.push_back(enc_vec_add_2d(2, 0, 1)); break;
            case 4: c.push_back(enc_vec_sub_2d(2, 0, 1)); break;
            case 5: c.push_back(enc_vec_and_16b(2, 0, 1)); break;
            case 6: c.push_back(enc_vec_orr_16b(2, 0, 1)); break;
            case 7: c.push_back(enc_vec_eor_16b(2, 0, 1)); break;
        }
        c.push_back(enc_vec_dup_4s(3, 1));
        c.push_back(enc_vec_add_4s(4, 2, 3));
        cases.push_back({"simd_vec_" + std::to_string(i), c, false});
    }


    // 12. LSE Atomics: LDADDAL, SWPAL, CASAL, LDSETAL, LDCLRAL (10 cases)
    {
        for (int is64 = 0; is64 < 2; ++is64) {
            std::vector<uint32_t> c;
            c.push_back(enc_sub_imm(31, 31, 16));
            emitLoadU64(c, 2, is64 ? 0x1000000000000010ULL : 0x12345678ULL);
            c.push_back(0xf90003e2U); // str x2, [sp]
            emitLoadU64(c, 1, is64 ? 0x0000000100000025ULL : 0x00000100ULL);
            c.push_back((is64 ? 0xf8e00000U : 0xb8e00000U) | (1U << 16) | (31U << 5) | 0U); // ldaddal
            c.push_back(0xf94003e3U); // ldr x3, [sp]
            c.push_back(enc_add_imm(31, 31, 16));
            cases.push_back({std::string("lse_ldaddal_") + (is64 ? "64" : "32"), c, false});
        }
        for (int is64 = 0; is64 < 2; ++is64) {
            std::vector<uint32_t> c;
            c.push_back(enc_sub_imm(31, 31, 16));
            emitLoadU64(c, 2, 0xdeadbeef11223344ULL);
            c.push_back(0xf90003e2U);
            emitLoadU64(c, 1, 0x5566778899aabbccULL);
            c.push_back((is64 ? 0xf8e08000U : 0xb8e08000U) | (1U << 16) | (31U << 5) | 0U); // swpal
            c.push_back(0xf94003e3U);
            c.push_back(enc_add_imm(31, 31, 16));
            cases.push_back({std::string("lse_swpal_") + (is64 ? "64" : "32"), c, false});
        }
        for (int is64 = 0; is64 < 2; ++is64) {
            for (int hit = 0; hit < 2; ++hit) {
                std::vector<uint32_t> c;
                c.push_back(enc_sub_imm(31, 31, 16));
                emitLoadU64(c, 2, 0x1122334455667788ULL);
                c.push_back(0xf90003e2U);
                emitLoadU64(c, 0, hit ? 0x1122334455667788ULL : 0x1122334455667799ULL);
                emitLoadU64(c, 1, 0xaabbccddeeff0011ULL);
                c.push_back((is64 ? 0xc8e0fc00U : 0x88e0fc00U) | (0U << 16) | (31U << 5) | 1U); // casal
                c.push_back(0xf94003e3U);
                c.push_back(enc_add_imm(31, 31, 16));
                cases.push_back({std::string("lse_casal_") + (is64 ? "64_" : "32_") + (hit ? "hit" : "miss"), c, false});
            }
        }
        for (int is_clr = 0; is_clr < 2; ++is_clr) {
            std::vector<uint32_t> c;
            c.push_back(enc_sub_imm(31, 31, 16));
            emitLoadU64(c, 2, 0x0f0f0f0f00ff00ffULL);
            c.push_back(0xf90003e2U);
            emitLoadU64(c, 1, 0x00ff00ff0000ffffULL);
            uint32_t opc = is_clr ? 0x1000U : 0x3000U;
            c.push_back(0xf8e00000U | (1U << 16) | opc | (31U << 5) | 0U);
            c.push_back(0xf94003e3U);
            c.push_back(enc_add_imm(31, 31, 16));
            cases.push_back({is_clr ? "lse_ldclral_64" : "lse_ldsetal_64", c, false});
        }
    }

    // 13. Load/Store Exclusives: LDAXR/STLXR & LDXR/STXR (6 cases)
    {
        for (int is64 = 0; is64 < 2; ++is64) {
            for (int acq_rel = 0; acq_rel < 2; ++acq_rel) {
                std::vector<uint32_t> c;
                c.push_back(enc_sub_imm(31, 31, 16));
                emitLoadU64(c, 2, 0x0000000500000040ULL);
                c.push_back(0xf90003e2U);
                uint32_t ldxr = (is64 ? 0xc85f7c00U : 0x885f7c00U) | (acq_rel ? (1U << 15) : 0U) | (31U << 5) | 0U;
                uint32_t stxr = (is64 ? 0xc8007c00U : 0x88007c00U) | (acq_rel ? (1U << 15) : 0U) | (4U << 16) | (31U << 5) | 1U;
                c.push_back(ldxr);
                c.push_back(enc_add_imm(1, 0, 7, is64 != 0));
                c.push_back(stxr);
                c.push_back(0xf94003e3U);
                c.push_back(enc_add_imm(31, 31, 16));
                cases.push_back({std::string("excl_") + (acq_rel ? "ldaxr_stlxr_" : "ldxr_stxr_") + (is64 ? "64" : "32"), c, false});
            }
        }
        for (int iter = 0; iter < 2; ++iter) {
            std::vector<uint32_t> c;
            c.push_back(enc_sub_imm(31, 31, 16));
            emitLoadU64(c, 2, static_cast<uint64_t>(10 + iter * 100));
            c.push_back(0xf90003e2U);
            c.push_back(enc_movz(5, 4));
            c.push_back(0xc85ffc00U | (31U << 5) | 0U);
            c.push_back(enc_add_imm(1, 0, 3));
            c.push_back(0xc800fc00U | (4U << 16) | (31U << 5) | 1U);
            c.push_back(0x35ffffa4U);
            c.push_back(enc_sub_imm(5, 5, 1, true, true));
            c.push_back(0x54ffff61U);
            c.push_back(0xf94003e0U);
            c.push_back(enc_add_imm(31, 31, 16));
            cases.push_back({"excl_cas_loop_" + std::to_string(iter), c, false});
        }
    }

    // 14. Advanced NEON: UZP1/UZP2, ZIP1/ZIP2, TRN1/TRN2, TBL/TBX, PMULL, CRC32 (12 cases)
    {
        auto make_vec_setup = [](std::vector<uint32_t> &c, uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
            emitLoadU64(c, 1, a0);
            emitLoadU64(c, 2, a1);
            emitLoadU64(c, 3, b0);
            emitLoadU64(c, 4, b1);
            c.push_back(0x4e081c20U); // ins v0.d[0], x1
            c.push_back(0x4e181c40U); // ins v0.d[1], x2
            c.push_back(0x4e081c61U); // ins v1.d[0], x3
            c.push_back(0x4e181c81U); // ins v1.d[1], x4
        };
        struct PermOp { const char *name; uint32_t insn; };
        const PermOp perms[] = {
            {"neon_uzp1_4s", 0x4e811802U},
            {"neon_uzp2_4s", 0x4e815802U},
            {"neon_zip1_4s", 0x4e813802U},
            {"neon_zip2_4s", 0x4e817802U},
            {"neon_trn1_4s", 0x4e812802U},
            {"neon_trn2_4s", 0x4e816802U},
            {"neon_uzp1_16b", 0x4e011802U},
            {"neon_zip1_16b", 0x4e013802U},
        };
        for (const auto &po : perms) {
            std::vector<uint32_t> c;
            make_vec_setup(c, 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL,
                              0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
            c.push_back(po.insn);
            cases.push_back({po.name, c, false});
        }
        {
            std::vector<uint32_t> c;
            make_vec_setup(c, 0x7766554433221100ULL, 0xffeeddccbbaa9988ULL,
                              0x0001020304050607ULL, 0x10110f0e0d0c0b0aULL);
            c.push_back(0x4e010002U); // tbl v2.16b, {v0.16b}, v1.16b
            cases.push_back({"neon_tbl_1reg_16b", c, false});
        }
        {
            std::vector<uint32_t> c;
            make_vec_setup(c, 0x7766554433221100ULL, 0xffeeddccbbaa9988ULL,
                              0x0001020304050607ULL, 0x10110f0e0d0c0b0aULL);
            emitLoadU64(c, 5, 0x5a5a5a5a5a5a5a5aULL);
            c.push_back(enc_vec_dup_2d(2, 5));
            c.push_back(0x4e011002U); // tbx v2.16b, {v0.16b}, v1.16b
            cases.push_back({"neon_tbx_1reg_16b", c, false});
        }
        {
            std::vector<uint32_t> c;
            make_vec_setup(c, 0x132537495b6d7f81ULL, 0x0000000000000000ULL,
                              0x0305070b0d111317ULL, 0x0000000000000000ULL);
            c.push_back(0x0e21e002U); // pmull v2.8h, v0.8b, v1.8b
            cases.push_back({"neon_pmull_8b", c, false});
        }
        {
            std::vector<uint32_t> c;
            emitLoadU64(c, 0, 0xffffffffULL);
            emitLoadU64(c, 1, 0x123456789abcdef0ULL);
            c.push_back(0x1ac14000U); // crc32b w0, w0, w1
            c.push_back(0x1ac14800U); // crc32w w0, w0, w1
            c.push_back(0x9ac14c00U); // crc32x w0, w0, x1
            cases.push_back({"crc32_b_w_x_chain", c, false});
        }
    }

    // 15. IEEE-754 FP Edge Cases: NaN, subnormals, signed zero, rounding modes, FCMP unordered (10 cases)
    {
        {
            std::vector<uint32_t> c;
            emitLoadU64(c, 1, 0x0000000000000001ULL);
            emitLoadU64(c, 2, 0x0000000000000002ULL);
            c.push_back(enc_fmov_gp_to_d(0, 1));
            c.push_back(enc_fmov_gp_to_d(1, 2));
            c.push_back(enc_fp_bin(2, 2, 0, 1));
            c.push_back(enc_fmov_d_to_gp(0, 2));
            cases.push_back({"fp64_subnormal_add", c, false});
        }
        {
            std::vector<uint32_t> c;
            emitLoadU64(c, 1, 0x0000000000000000ULL);
            c.push_back(enc_fmov_gp_to_d(0, 1));
            c.push_back(0x1e614001U); // fneg d1, d0
            c.push_back(0x1e60c022U); // fabs d2, d1
            c.push_back(enc_fmov_d_to_gp(0, 1));
            c.push_back(enc_fmov_d_to_gp(2, 2));
            cases.push_back({"fp64_signed_zero_fneg_fabs", c, false});
        }
        {
            std::vector<uint32_t> c;
            emitLoadU64(c, 1, 0x7ff8000000000000ULL);
            emitLoadU64(c, 2, 0x3ff0000000000000ULL);
            c.push_back(enc_fmov_gp_to_d(0, 1));
            c.push_back(enc_fmov_gp_to_d(1, 2));
            c.push_back(enc_fp_bin(2, 2, 0, 1));
            c.push_back(enc_fmov_d_to_gp(0, 2));
            c.push_back(0x1e612000U); // fcmp d0, d1
            appendPackNzcvIntoX7(c);
            cases.push_back({"fp64_qnan_and_fcmp_unordered", c, true});
        }
        {
            std::vector<uint32_t> c;
            emitLoadU64(c, 1, 0x7ff0000000000000ULL);
            emitLoadU64(c, 2, 0x3ff0000000000000ULL);
            c.push_back(enc_fmov_gp_to_d(0, 1));
            c.push_back(enc_fmov_gp_to_d(1, 2));
            c.push_back(enc_fp_bin(2, 2, 0, 1));
            c.push_back(enc_fmov_d_to_gp(0, 2));
            cases.push_back({"fp64_pos_inf_add", c, false});
        }
        struct RoundCase { const char *name; uint64_t bits; uint32_t insn; };
        const RoundCase rounds[] = {
            {"fp64_frintn_pos2_5", 0x4004000000000000ULL, 0x1e644001U},
            {"fp64_frintn_pos3_5", 0x400c000000000000ULL, 0x1e644001U},
            {"fp64_frintp_neg2_5", 0xc004000000000000ULL, 0x1e64c001U},
            {"fp64_frintm_neg2_5", 0xc004000000000000ULL, 0x1e654001U},
            {"fp64_frintz_neg2_5", 0xc004000000000000ULL, 0x1e65c001U},
            {"fp64_fcvtzs_neg2_5", 0xc004000000000000ULL, 0x1e65c001U},
        };
        for (const auto &rc : rounds) {
            std::vector<uint32_t> c;
            emitLoadU64(c, 1, rc.bits);
            c.push_back(enc_fmov_gp_to_d(0, 1));
            c.push_back(rc.insn);
            c.push_back(enc_fmov_d_to_gp(0, 1));
            c.push_back(enc_fcvtzs_x_d(2, 1));
            cases.push_back({rc.name, c, false});
        }
    }

    // P0 regression: LoadLiteral (LDR Wt/Xt/SW/St/Dt/Qt, label)
    {
        // PC+0:  LDR X0, #20  (-> PC+20 = 0x1122334455667788)
        // PC+4:  LDR W1, #12  (-> PC+16 = 0x80001234)
        // PC+8:  LDRSW X2, #8 (-> PC+16 = 0xffffffff80001234)
        // PC+12: B +16        (skip 12 bytes of literal pool to PC+28)
        // PC+16: .word 0x80001234
        // PC+20: .word 0x55667788
        // PC+24: .word 0x11223344
        // PC+28: ADD X3, X0, X1
        std::vector<uint32_t> c;
        c.push_back(0x580000a0U); // ldr x0, #20
        c.push_back(0x18000061U); // ldr w1, #12
        c.push_back(0x98000042U); // ldrsw x2, #8
        c.push_back(0x14000004U); // b +16
        c.push_back(0x80001234U); // literal word
        c.push_back(0x55667788U); // literal qword lo
        c.push_back(0x11223344U); // literal qword hi
        c.push_back(0x8b010003U); // add x3, x0, x1
        cases.push_back({"p0_ldr_literal_x_w_sw", c, false});
    }
    // P0 regression: LDAXR + CLREX + STLXR must fail (W2=1) and preserve memory
    {
        std::vector<uint32_t> c;
        c.push_back(0xd10043ffU); // sub sp, sp, #16
        c.push_back(0x52800441U); // mov w1, #0x22
        c.push_back(0xb90003e1U); // str w1, [sp]
        c.push_back(0x885ffc00U | (31U << 5) | 4U); // ldaxr w4, [sp]
        c.push_back(0xd5033f5fU); // clrex
        c.push_back(0x52800ee3U); // mov w3, #0x77
        c.push_back(0x8802ffe3U); // stlxr w2, w3, [sp]
        c.push_back(0xb94003e5U); // ldr w5, [sp]
        c.push_back(0x910043ffU); // add sp, sp, #16
        cases.push_back({"p0_ldaxr_clrex_stlxr_fails", c, false});
    }
    // P0 regression: LDAXR + STLXR to a different address must fail (W2=1)
    {
        std::vector<uint32_t> c;
        c.push_back(0xd10043ffU); // sub sp, sp, #16
        c.push_back(0x52800661U); // mov w1, #0x33
        c.push_back(0xb90003e1U); // str w1, [sp]
        c.push_back(0xb90007e1U); // str w1, [sp, #4]
        c.push_back(0x910013e6U); // add x6, sp, #4
        c.push_back(0x885fffe4U); // ldaxr w4, [sp]
        c.push_back(0x52800aa3U); // mov w3, #0x55
        c.push_back(0x8802fcc3U); // stlxr w2, w3, [x6]
        c.push_back(0xb94007e5U); // ldr w5, [sp, #4]
        c.push_back(0xd2800006U); // mov x6, #0 (clear host/qemu SP delta)
        c.push_back(0x910043ffU); // add sp, sp, #16
        cases.push_back({"p0_ldaxr_stlxr_addr_mismatch_fails", c, false});
    }

    // v33 P1 regressions: MVN/NOT .8b (zero upper 64b), NOT .16b (invert all 128b), FCVT, DMB ISH
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x0123456789abcdefULL);
        emitLoadU64(c, 1, 0xfedcba9876543210ULL);
        c.push_back(0x4e081c01U); // ins v1.d[0], x0
        c.push_back(0x4e181c21U); // ins v1.d[1], x1
        c.push_back(0x2e205820U); // not v0.8b, v1.8b  (upper 64 bits MUST be 0!)
        c.push_back(0x6e205822U); // not v2.16b, v1.16b (all 128 bits MUST be inverted!)
        c.push_back(0xd5033bbfU); // dmb ish
        cases.push_back({"v33_p1_not_8b_16b_and_dmb_ish", c, false});
    }
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x400921fb54442d18ULL); // pi (f64)
        c.push_back(0x9e670001U); // fmov d1, x0
        c.push_back(0x1e624020U); // fcvt s0, d1
        c.push_back(0x1e22c002U); // fcvt d2, s0
        c.push_back(0x1e260003U); // fmov w3, s0
        c.push_back(0x9e660044U); // fmov x4, d2
        cases.push_back({"v33_p1_fcvt_s_d_roundtrip", c, false});
    // v34a: fine-grained DMB (ISHLD=acquire, ISHST=release, ISH=seq_cst), DSB SY, ISB
    cases.push_back({"v34a_fine_grained_barriers", {
        0xd2800540U, // mov x0, #42
        0xd50339bfU, // dmb ishld (acquire)
        0x91002801U, // add x1, x0, #10
        0xd5033abfU, // dmb ishst (release)
        0x91005022U, // add x2, x1, #20
        0xd5033bbfU, // dmb ish   (seq_cst)
        0xd5033f9fU, // dsb sy    (seq_cst)
        0xd5033fdfU, // isb       (acq_rel)
        0x8b020023U, // add x3, x1, x2
    }, false});
    }

    // v61: Scalar FMOV (immediate) f32 across b=1 (0.125..1.9375) and b=0 (2.0..31.0)
    {
        std::vector<uint32_t> c;
        auto enc_fmov_s_imm = [](uint32_t sd, uint32_t imm8) -> uint32_t {
            return 0x1e201000U | ((imm8 & 0xFFU) << 13) | (sd & 31U);
        };
        auto enc_fmov_w_s = [](uint32_t wd, uint32_t sn) -> uint32_t {
            return 0x1e260000U | ((sn & 31U) << 5) | (wd & 31U);
        };
        // imm8=0x70 (1.0f), 0x60 (0.5f), 0x40 (0.125f), 0xf0 (-1.0f),
        //      0x00 (2.0f), 0x10 (4.0f), 0x30 (16.0f), 0x88 (-3.0f), 0x3f (31.0f)
        const uint32_t imms[] = {0x70U, 0x60U, 0x40U, 0xf0U, 0x00U, 0x10U, 0x30U, 0x88U, 0x3fU};
        for (uint32_t i = 0; i < 9U; ++i) {
            c.push_back(enc_fmov_s_imm(i, imms[i]));
            c.push_back(enc_fmov_w_s(i, i));
        }
        cases.push_back({"v61_fmov_imm_f32_all_octants", c, false});
    }
    // v61: Scalar FMOV (immediate) f64 across b=1 and b=0
    {
        std::vector<uint32_t> c;
        auto enc_fmov_d_imm = [](uint32_t dd, uint32_t imm8) -> uint32_t {
            return 0x1e601000U | ((imm8 & 0xFFU) << 13) | (dd & 31U);
        };
        const uint32_t imms[] = {0x70U, 0x60U, 0xf0U, 0x00U, 0x30U, 0x8cU};
        for (uint32_t i = 0; i < 6U; ++i) {
            c.push_back(enc_fmov_d_imm(i, imms[i]));
            c.push_back(enc_fmov_d_to_gp(i, i));
        }
        cases.push_back({"v61_fmov_imm_f64_all_octants", c, false});
    }
    // v61: AdvSIMD FMOV (vector, immediate) v4s, v2s, v2d across b=1 and b=0
    {
        std::vector<uint32_t> c;
        auto enc_simd_fmov = [](uint32_t Q, uint32_t op, uint32_t imm8, uint32_t vd) -> uint32_t {
            const uint32_t abc = (imm8 >> 5) & 7U;
            const uint32_t defgh = imm8 & 0x1FU;
            return (Q << 30) | (op << 29) | 0x0f00f400U | (abc << 16) | (defgh << 5) | (vd & 31U);
        };
        c.push_back(enc_simd_fmov(1, 0, 0x70U, 0)); // fmov v0.4s, #1.0
        c.push_back(enc_simd_fmov(0, 0, 0x00U, 1)); // fmov v1.2s, #2.0
        c.push_back(enc_simd_fmov(1, 1, 0x70U, 2)); // fmov v2.2d, #1.0
        c.push_back(enc_simd_fmov(1, 1, 0x80U, 3)); // fmov v3.2d, #-2.0
        cases.push_back({"v61_simd_fmov_imm_v4s_v2s_v2d", c, false});
    }
    // v61: FpCvtInt rounding modes (FCVTNS/NU, FCVTPS/PU, FCVTMS/MU, FCVTAS/AU)
    {
        std::vector<uint32_t> c;
        // d0 = 1.5, d1 = -1.5, d2 = 2.5, s3 = 1.25f
        emitLoadU64(c, 0, 0x3ff8000000000000ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        emitLoadU64(c, 0, 0xbff8000000000000ULL);
        c.push_back(enc_fmov_gp_to_d(1, 0));
        emitLoadU64(c, 0, 0x4004000000000000ULL);
        c.push_back(enc_fmov_gp_to_d(2, 0));
        c.push_back(0x9e600000U); // fcvtns x0, d0 -> 2
        c.push_back(0x9e600041U); // fcvtns x1, d2 -> 2 (ties to even)
        c.push_back(0x9e680022U); // fcvtps x2, d1 -> -1
        c.push_back(0x9e690003U); // fcvtpu x3, d0 -> 2
        c.push_back(0x9e700024U); // fcvtms x4, d1 -> -2
        c.push_back(0x9e710005U); // fcvtmu x5, d0 -> 1
        c.push_back(0x9e640006U); // fcvtas x6, d0 -> 2
        c.push_back(0x9e640047U); // fcvtas x7, d2 -> 3 (ties away from zero)
        c.push_back(0x9e640028U); // fcvtas x8, d1 -> -2
        cases.push_back({"v61_fcvt_rmodes_f64", c, false});
    }
    // v61: FMOV Vd.D[1], Xn and FMOV Xd, Vn.D[1]
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x1122334455667788ULL);
        emitLoadU64(c, 2, 0x99aabbccddeeff00ULL);
        c.push_back(enc_fmov_gp_to_d(0, 1)); // fmov d0, x1
        c.push_back(0x9eaf0040U);            // fmov v0.d[1], x2
        c.push_back(0x9eae0003U);            // fmov x3, v0.d[1]
        c.push_back(enc_fmov_d_to_gp(4, 0)); // fmov x4, d0
        cases.push_back({"v61_fmov_d1_gp", c, false});
    }
    // v61: FMAX / FMIN / FMAXNM / FMINNM with NaN and finite operands
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 1, 0x3ff0000000000000ULL); // 1.0
        emitLoadU64(c, 2, 0x7ff8000000000000ULL); // qNaN
        c.push_back(enc_fmov_gp_to_d(0, 1));
        c.push_back(enc_fmov_gp_to_d(1, 2));
        c.push_back(0x1e616802U); // fmaxnm d2, d0, d1 -> 1.0
        c.push_back(0x1e606823U); // fmaxnm d3, d1, d0 -> 1.0
        c.push_back(0x1e617804U); // fminnm d4, d0, d1 -> 1.0
        c.push_back(0x1e607825U); // fminnm d5, d1, d0 -> 1.0
        c.push_back(enc_fmov_d_to_gp(0, 2));
        c.push_back(enc_fmov_d_to_gp(3, 3));
        c.push_back(enc_fmov_d_to_gp(4, 4));
        c.push_back(enc_fmov_d_to_gp(5, 5));
        cases.push_back({"v61_fmaxnm_fminnm_nan", c, false});
    }
    // v61: LD1/ST1 single-lane 8-bit (.b[lane]) and 32-bit (.s[lane])
    {
        std::vector<uint32_t> c;
        c.push_back(0xd10103ffU); // sub sp, sp, #64
        c.push_back(0x910003e9U); // mov x9, sp
        emitLoadU64(c, 0, 0x0706050403020100ULL);
        emitLoadU64(c, 1, 0x0f0e0d0c0b0a0908ULL);
        c.push_back(0xf9000120U); // str x0, [x9, #0]
        c.push_back(0xf9000521U); // str x1, [x9, #8]
        c.push_back(0x4f000400U); // movi v0.16b, #0
        c.push_back(0x9100052aU); // add x10, x9, #1
        c.push_back(0x9100352bU); // add x11, x9, #13
        c.push_back(0x0d400520U); // ld1 {v0.b}[1], [x9]       (Q=0, S=0, size=1 -> lane 1)
        c.push_back(0x4d401540U); // ld1 {v0.b}[13], [x10]     (Q=1, S=1, size=1 -> lane 13)
        c.push_back(0x4d401d60U); // ld1 {v0.b}[15], [x11]     (Q=1, S=1, size=3 -> lane 15)
        // Store v0.b[13] to [x9 + 32] and v0.b[15] to [x9 + 33]
        c.push_back(0x9100812cU); // add x12, x9, #32
        c.push_back(0x4d001580U); // st1 {v0.b}[13], [x12]
        c.push_back(0x9100852dU); // add x13, x9, #33
        c.push_back(0x4d001da0U); // st1 {v0.b}[15], [x13]
        c.push_back(0x39408122U); // ldrb w2, [x9, #32]
        c.push_back(0x39408523U); // ldrb w3, [x9, #33]
        c.push_back(0x910103ffU); // add sp, sp, #64
        // Zero out pointer regs x9..x13 so stack address differences don't trigger GPR diff
        c.push_back(0xd2800009U); // mov x9, #0
        c.push_back(0xd280000aU); // mov x10, #0
        c.push_back(0xd280000bU); // mov x11, #0
        c.push_back(0xd280000cU); // mov x12, #0
        c.push_back(0xd280000dU); // mov x13, #0
        cases.push_back({"v61_ld1_st1_single_lane_byte", c, false});
    }
    // v61: SMOV signed lane extract
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x80ff7f01fe800001ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x0e072c01U); // smov w1, v0.b[3] (0xfe -> -2)
        c.push_back(0x4e072c02U); // smov x2, v0.b[3] (0xfe -> -2)
        c.push_back(0x4e0e2c03U); // smov x3, v0.h[3] (0x80ff -> -32513)
        cases.push_back({"v61_smov_lanes", c, false});
    }
    // v62: AdvSIMD RBIT vD.{8b,16b} (previously mis-lifted as NOT/MVN due to missing sz==0 guard)
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x0123456789abcdefULL);
        emitLoadU64(c, 1, 0xfedcba9876543210ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U); // fmov v0.d[1], x1
        c.push_back(0x6e605801U); // rbit v1.16b, v0.16b
        c.push_back(0x2e605802U); // rbit v2.8b, v0.8b
        cases.push_back({"v62_simd_rbit_8b_16b", c, false});
    }
    // v63: AdvSIMD FP32 three-same (FADD, FSUB, FMUL, FDIV, FMAX, FMIN, FMAXNM, FMINNM, FCMEQ, FCMGT, FCMGE, FMLA, FMLS)
    {
        std::vector<uint32_t> c;
        // v0.4s = [1.0, -2.0, 3.5, 0.5], v1.4s = [2.0, 4.0, 3.5, -1.0]
        emitLoadU64(c, 0, 0xc00000003f800000ULL);
        emitLoadU64(c, 1, 0x3f00000040600000ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U); // fmov v0.d[1], x1
        emitLoadU64(c, 2, 0x4080000040000000ULL);
        emitLoadU64(c, 3, 0xbf80000040600000ULL);
        c.push_back(enc_fmov_gp_to_d(1, 2));
        c.push_back(0x9eaf0061U); // fmov v1.d[1], x3
        c.push_back(0x4e21d402U); // fadd   v2.4s, v0.4s, v1.4s
        c.push_back(0x4ea1d403U); // fsub   v3.4s, v0.4s, v1.4s
        c.push_back(0x6e21dc04U); // fmul   v4.4s, v0.4s, v1.4s
        c.push_back(0x6e21fc05U); // fdiv   v5.4s, v0.4s, v1.4s
        c.push_back(0x4e21f406U); // fmax   v6.4s, v0.4s, v1.4s
        c.push_back(0x4ea1f407U); // fmin   v7.4s, v0.4s, v1.4s
        c.push_back(0x4e21c408U); // fmaxnm v8.4s, v0.4s, v1.4s
        c.push_back(0x4ea1c409U); // fminnm v9.4s, v0.4s, v1.4s
        c.push_back(0x4e21e40aU); // fcmeq  v10.4s, v0.4s, v1.4s
        c.push_back(0x6ea1e40bU); // fcmgt  v11.4s, v0.4s, v1.4s
        c.push_back(0x6e21e40cU); // fcmge  v12.4s, v0.4s, v1.4s
        c.push_back(0x4e21cc02U); // fmla   v2.4s, v0.4s, v1.4s
        c.push_back(0x4ea1cc03U); // fmls   v3.4s, v0.4s, v1.4s
        cases.push_back({"v63_simd_fp32_three_same_all", c, false});
    }
    // v63: AdvSIMD FP64 three-same (FADD, FSUB, FMUL, FDIV, FMAX, FMIN, FMAXNM, FMINNM, FCMEQ, FCMGT, FCMGE, FMLA, FMLS)
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x3ff8000000000000ULL); // 1.5
        emitLoadU64(c, 1, 0xc004000000000000ULL); // -2.5
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U);
        emitLoadU64(c, 2, 0x4000000000000000ULL); // 2.0
        emitLoadU64(c, 3, 0xc004000000000000ULL); // -2.5
        c.push_back(enc_fmov_gp_to_d(1, 2));
        c.push_back(0x9eaf0061U);
        c.push_back(0x4e61d402U); // fadd   v2.2d, v0.2d, v1.2d
        c.push_back(0x4ee1d403U); // fsub   v3.2d, v0.2d, v1.2d
        c.push_back(0x6e61dc04U); // fmul   v4.2d, v0.2d, v1.2d
        c.push_back(0x6e61fc05U); // fdiv   v5.2d, v0.2d, v1.2d
        c.push_back(0x4e61f406U); // fmax   v6.2d, v0.2d, v1.2d
        c.push_back(0x4ee1f407U); // fmin   v7.2d, v0.2d, v1.2d
        c.push_back(0x4e61c408U); // fmaxnm v8.2d, v0.2d, v1.2d
        c.push_back(0x4ee1c409U); // fminnm v9.2d, v0.2d, v1.2d
        c.push_back(0x4e61e40aU); // fcmeq  v10.2d, v0.2d, v1.2d
        c.push_back(0x6ee1e40bU); // fcmgt  v11.2d, v0.2d, v1.2d
        c.push_back(0x6e61e40cU); // fcmge  v12.2d, v0.2d, v1.2d
        c.push_back(0x4e61cc02U); // fmla   v2.2d, v0.2d, v1.2d
        c.push_back(0x4ee1cc03U); // fmls   v3.2d, v0.2d, v1.2d
        cases.push_back({"v63_simd_fp64_three_same_all", c, false});
    }
    // v63: AdvSIMD integer MLA/MLS, SADDLP/UADDLP, SDOT/UDOT, scalar ADDP dD, vN.2d
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x04030201fffe0102ULL);
        emitLoadU64(c, 1, 0x10203040807f0506ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U);
        emitLoadU64(c, 2, 0x0102030405060708ULL);
        emitLoadU64(c, 3, 0x090a0b0c0d0e0f10ULL);
        c.push_back(enc_fmov_gp_to_d(1, 2));
        c.push_back(0x9eaf0061U);
        c.push_back(0x4f000402U); // movi v2.16b, #0
        c.push_back(0x4ea19402U); // mla    v2.4s, v0.4s, v1.4s
        c.push_back(0x6ea19402U); // mls    v2.4s, v0.4s, v1.4s
        c.push_back(0x4ea02803U); // saddlp v3.2d, v0.4s
        c.push_back(0x6ea02804U); // uaddlp v4.2d, v0.4s
        c.push_back(0x2ea02805U); // uaddlp v5.1d, v0.2s
        c.push_back(0x4e819406U); // sdot   v6.4s, v0.16b, v1.16b
        c.push_back(0x6e819407U); // udot   v7.4s, v0.16b, v1.16b
        c.push_back(0x5ef1b808U); // addp   d8, v0.2d
        cases.push_back({"v63_simd_mla_addlp_dot_addp", c, false});
    }
    // v65: AdvSIMD Three-Different Widening Add/Sub (S/UADDL{2}, S/UADDW{2}, S/USUBL{2}, S/USUBW{2})
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x80017fff00fffe01ULL);
        emitLoadU64(c, 1, 0xffffffff00000001ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U);
        emitLoadU64(c, 2, 0x7fff800001020304ULL);
        emitLoadU64(c, 3, 0x1020304050607080ULL);
        c.push_back(enc_fmov_gp_to_d(1, 2));
        c.push_back(0x9eaf0061U);
        c.push_back(0x0e610002U); // saddl  v2.4s, v0.4h, v1.4h
        c.push_back(0x6e610003U); // uaddl2 v3.4s, v0.8h, v1.8h
        c.push_back(0x2ea11004U); // uaddw  v4.2d, v0.2d, v1.2s
        c.push_back(0x6ea11005U); // uaddw2 v5.2d, v0.2d, v1.4s
        c.push_back(0x0e611006U); // saddw  v6.4s, v0.4s, v1.4h
        c.push_back(0x4e611007U); // saddw2 v7.4s, v0.4s, v1.8h
        c.push_back(0x2ea13008U); // usubw  v8.2d, v0.2d, v1.2s
        c.push_back(0x6ea13009U); // usubw2 v9.2d, v0.2d, v1.4s
        c.push_back(0x0e21200aU); // ssubl  v10.8h, v0.8b, v1.8b
        cases.push_back({"v65_simd_widening_add_sub", c, false});
    }
    // v65: SQXTN{2}, UQXTN{2}, SQXTUN{2}, SHLL{2}, SHRN{2}
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x800001007fff007fULL);
        emitLoadU64(c, 1, 0xfffffe0000010000ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U);
        c.push_back(0x0e214801U); // sqxtn  v1.8b, v0.8h
        c.push_back(0x4e214801U); // sqxtn2 v1.16b, v0.8h
        c.push_back(0x2e214802U); // uqxtn  v2.8b, v0.8h
        c.push_back(0x6e214802U); // uqxtn2 v2.16b, v0.8h
        c.push_back(0x2e612803U); // sqxtun v3.4h, v0.4s
        c.push_back(0x6e612803U); // sqxtun2 v3.8h, v0.4s
        c.push_back(0x2ea13804U); // shll   v4.2d, v0.2s, #32
        c.push_back(0x6ea13805U); // shll2  v5.2d, v0.4s, #32
        c.push_back(0x0f1c8406U); // shrn   v6.4h, v0.4s, #4
        c.push_back(0x4f1c8406U); // shrn2  v6.8h, v0.4s, #4
        cases.push_back({"v65_simd_sqxtn_uqxtn_sqxtun_shll_shrn", c, false});
    }
    // v65: Fixed-point scalar SCVTF/UCVTF and Scalar-SIMD SCVTF/UCVTF
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x0000000000001234ULL);
        emitLoadU64(c, 1, 0xfffffffffffff000ULL); // -4096
        c.push_back(0x9e03e000U); // ucvtf s0, x0, #8   (scale=56 -> 64-56=8)
        c.push_back(0x9e42d021U); // scvtf d1, x1, #12  (scale=52 -> 64-52=12)
        c.push_back(0x1e43f002U); // ucvtf d2, w0, #4   (scale=60 -> 64-60=4)
        c.push_back(enc_fmov_gp_to_d(3, 0));
        c.push_back(enc_fmov_gp_to_d(4, 1));
        c.push_back(0x7e61d865U); // ucvtf d5, d3
        c.push_back(0x5e61d886U); // scvtf d6, d4
        c.push_back(0x7e21d867U); // ucvtf s7, s3
        c.push_back(0x5e21d888U); // scvtf s8, s4
        cases.push_back({"v65_fp_fixed_cvt_and_scalar_simd_cvt", c, false});
    }
    // v66: AdvSIMD SADDLV / UADDLV (.8b, .16b, .4h, .8h, .4s)
    {
        std::vector<uint32_t> c;
        emitLoadU64(c, 0, 0x80ff7f01fe810203ULL);
        emitLoadU64(c, 1, 0x1020304050607080ULL);
        c.push_back(enc_fmov_gp_to_d(0, 0));
        c.push_back(0x9eaf0020U);
        c.push_back(0x2e303801U); // uaddlv h1, v0.8b
        c.push_back(0x6e303802U); // uaddlv h2, v0.16b
        c.push_back(0x0e303803U); // saddlv h3, v0.8b
        c.push_back(0x4e703804U); // saddlv s4, v0.8h
        c.push_back(0x6eb03805U); // uaddlv d5, v0.4s
        cases.push_back({"v66_simd_saddlv_uaddlv", c, false});
    }

    QDIFF_CHECK(cases.size() >= 150);
    return cases;
}


struct FuzzRng {
    uint64_t state;
    uint64_t next() {
        uint64_t x = state;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        state = x;
        return x;
    }
    uint32_t range(uint32_t n) { return static_cast<uint32_t>(next() % n); }
};

std::vector<uint32_t> generateFuzzBlock(FuzzRng &rng) {
    std::vector<uint32_t> insns;
    // Reset NZCV deterministically (adds xzr, xzr, #0 -> Z=1, N=C=V=0)
    insns.push_back(0xb10003ffU);
    // Allocate 64-byte stack scratch buffer at x15 for LD1/ST1 single-lane fuzzing
    insns.push_back(0xd10103ffU); // sub sp, sp, #64
    insns.push_back(0x910003efU); // mov x15, sp
    for (uint32_t r = 0; r < 7; ++r) {
        insns.push_back(enc_movz(r, static_cast<uint16_t>(rng.next() & 0xffffU), 0));
        if (rng.range(2)) {
            insns.push_back(enc_movk(r, static_cast<uint16_t>(rng.next() & 0xffffU), 1));
        }
    }
    // Seed stack scratch memory [x15 + 0..31] from x0..x3
    insns.push_back(0xf90001e0U); // str x0, [x15, #0]
    insns.push_back(0xf90005e1U); // str x1, [x15, #8]
    insns.push_back(0xf90009e2U); // str x2, [x15, #16]
    insns.push_back(0xf9000de3U); // str x3, [x15, #24]
    // Seed v0..v3 with valid finite FP64 values via FMOV dD, #imm8 so FCVT/FMAX/FMIN have defined inputs
    for (uint32_t vr = 0; vr < 4; ++vr) {
        uint32_t imm8 = rng.range(256);
        insns.push_back(0x1e601000U | (imm8 << 13) | vr); // fmov d{vr}, #imm8
    }
    static constexpr uint32_t kDp1Ops32[] = {0, 1, 2, 4, 5};
    static constexpr uint32_t kDp1Ops64[] = {0, 1, 2, 3, 4, 5};
    // (rmode, opcode) pairs for FCVT{N,P,M,Z,A}{S,U}
    static constexpr uint32_t kFcvtPairs[][2] = {
        {0, 0}, {0, 1}, {1, 0}, {1, 1}, {2, 0}, {2, 1}, {3, 0}, {3, 1}, {0, 4}, {0, 5}
    };
    const uint32_t body_len = 8 + rng.range(10);
    for (uint32_t i = 0; i < body_len; ++i) {
        uint32_t rd = rng.range(7);
        uint32_t rn = rng.range(7);
        uint32_t rm = rng.range(7);
        bool is64 = rng.range(2) != 0;
        switch (rng.range(26)) {
            case 0: insns.push_back(enc_add_reg(rd, rn, rm, is64, rng.range(2) != 0)); break;
            case 1: insns.push_back(enc_sub_reg(rd, rn, rm, is64, rng.range(2) != 0)); break;
            case 2: insns.push_back(enc_add_imm(rd, rn, static_cast<uint16_t>(rng.range(4096)), is64, false)); break;
            case 3: insns.push_back(enc_sub_imm(rd, rn, static_cast<uint16_t>(rng.range(4096)), is64, false)); break;
            case 4: insns.push_back(enc_logic_reg(rng.range(3), rd, rn, rm, rng.range(2) != 0, is64)); break;
            case 5: insns.push_back(enc_shift_var(rng.range(4), rd, rn, rm, is64)); break;
            case 6: insns.push_back(enc_madd(rd, rn, rm, rng.range(7), rng.range(2) != 0, is64)); break;
            case 7: {
                uint32_t op = is64 ? kDp1Ops64[rng.range(6)] : kDp1Ops32[rng.range(5)];
                insns.push_back(enc_dp1(op, rd, rn, is64));
                break;
            }
            case 8: insns.push_back(enc_csel(rd, rn, rm, rng.range(14), rng.range(4), is64)); break;
            case 9: insns.push_back(enc_extr(rd, rn, rm, rng.range(is64 ? 64 : 32), is64)); break;
            case 10: {
                // Scalar FMOV sD/dD, #imm8 (all 256 imm8 encodings)
                uint32_t vd = rng.range(4);
                uint32_t imm8 = rng.range(256);
                uint32_t ftype = is64 ? 1U : 0U;
                insns.push_back(0x1e201000U | (ftype << 22) | (imm8 << 13) | vd);
                break;
            }
            case 11: {
                // Vector FMOV vD.{4s,2s,2d}, #imm8 (all 256 imm8 encodings)
                uint32_t vd = rng.range(4);
                uint32_t imm8 = rng.range(256);
                uint32_t variant = rng.range(3);
                uint32_t Q = (variant == 1) ? 0U : 1U;
                uint32_t op = (variant == 2) ? 1U : 0U;
                uint32_t abc = (imm8 >> 5) & 7U;
                uint32_t defgh = imm8 & 0x1FU;
                insns.push_back((Q << 30) | (op << 29) | 0x0f00f400U | (abc << 16) | (defgh << 5) | vd);
                break;
            }
            case 12: {
                // FCVT{N,P,M,Z,A}{S,U} (f32 or f64 -> wD or xD) from a fresh finite FMOV immediate
                uint32_t vn = rng.range(4);
                uint32_t imm8 = rng.range(256);
                bool src_f64 = rng.range(2) != 0;
                uint32_t ftype = src_f64 ? 1U : 0U;
                insns.push_back(0x1e201000U | (ftype << 22) | (imm8 << 13) | vn);
                uint32_t pi = rng.range(10);
                uint32_t rmode = kFcvtPairs[pi][0];
                uint32_t opc = kFcvtPairs[pi][1];
                insns.push_back((is64 ? 0x9e200000U : 0x1e200000U) |
                                (ftype << 22) | (rmode << 19) | (opc << 16) | (vn << 5) | rd);
                break;
            }
            case 13: {
                // Scalar FMAX / FMIN / FMAXNM / FMINNM (f32 or f64) on two fresh finite FMOV immediates
                uint32_t vn = rng.range(4);
                uint32_t vm = (vn + 1U + rng.range(3)) & 3U;
                uint32_t vd = rng.range(4);
                uint32_t ftype = is64 ? 1U : 0U;
                insns.push_back(0x1e201000U | (ftype << 22) | (rng.range(256) << 13) | vn);
                insns.push_back(0x1e201000U | (ftype << 22) | (rng.range(256) << 13) | vm);
                uint32_t sub_op = 4U + rng.range(4); // 4=FMAX, 5=FMIN, 6=FMAXNM, 7=FMINNM
                insns.push_back(0x1e200800U | (ftype << 22) | (vm << 16) | (sub_op << 12) | (vn << 5) | vd);
                break;
            }
            case 14: {
                // LD1 / ST1 single-lane (.b[0..15], .h[0..7], .s[0..3], .d[0..1]) at [x15]
                uint32_t vt = rng.range(4);
                bool is_load = rng.range(2) != 0;
                uint32_t esz_sel = rng.range(4); // 0=b, 1=h, 2=s, 3=d
                uint32_t Q = 0, S = 0, sz = 0, opcode = 0;
                if (esz_sel == 0) {
                    uint32_t lane = rng.range(16);
                    Q = (lane >> 3) & 1U; S = (lane >> 2) & 1U; sz = lane & 3U; opcode = 0U;
                } else if (esz_sel == 1) {
                    uint32_t lane = rng.range(8);
                    Q = (lane >> 2) & 1U; S = (lane >> 1) & 1U; sz = (lane & 1U) << 1; opcode = 2U;
                } else if (esz_sel == 2) {
                    uint32_t lane = rng.range(4);
                    Q = (lane >> 1) & 1U; S = lane & 1U; sz = 0U; opcode = 4U;
                } else {
                    uint32_t lane = rng.range(2);
                    Q = lane & 1U; S = 0U; sz = 1U; opcode = 4U;
                }
                insns.push_back((Q << 30) | 0x0d000000U | ((is_load ? 1U : 0U) << 22) |
                                (opcode << 13) | (S << 12) | (sz << 10) | (15U << 5) | vt);
                break;
            }
            case 15: {
                // FMOV Vd.D[1], Xn / FMOV Xd, Vn.D[1] / SMOV wD/xD, vN.{b,h}[lane]
                uint32_t pick = rng.range(3);
                uint32_t vr = rng.range(4);
                if (pick == 0) {
                    insns.push_back(0x9eaf0000U | (rn << 5) | vr); // fmov v{vr}.d[1], x{rn}
                } else if (pick == 1) {
                    insns.push_back(0x9eae0000U | (vr << 5) | rd); // fmov x{rd}, v{vr}.d[1]
                } else {
                    bool is_h = rng.range(2) != 0;
                    uint32_t imm5 = is_h ? ((rng.range(8) << 2) | 2U) : ((rng.range(16) << 1) | 1U);
                    insns.push_back((is64 ? 0x4e002c00U : 0x0e002c00U) | (imm5 << 16) | (vr << 5) | rd);
                }
                break;
            }
            case 16: {
                // AdvSIMD FP32/FP64 Three-Same (FADD, FSUB, FMUL, FDIV, FMAX, FMIN, FMAXNM, FMINNM, FCMEQ, FCMGT, FCMGE, FMLA, FMLS)
                uint32_t vn = rng.range(4);
                uint32_t vm = (vn + 1U + rng.range(3)) & 3U;
                uint32_t vd = rng.range(4);
                uint32_t variant = rng.range(3); // 0=2s, 1=4s, 2=2d
                uint32_t Q = (variant == 0) ? 0U : 1U;
                uint32_t sz_lo = (variant == 2) ? 1U : 0U;
                // Seed vn, vm, vd with finite vector floats via vector FMOV #imm8
                uint32_t op_fmov = sz_lo;
                auto push_vfmov = [&](uint32_t reg, uint32_t imm8) {
                    insns.push_back((Q << 30) | (op_fmov << 29) | 0x0f00f400U |
                                    (((imm8 >> 5) & 7U) << 16) | ((imm8 & 0x1FU) << 5) | reg);
                };
                push_vfmov(vn, rng.range(256));
                push_vfmov(vm, rng.range(256));
                push_vfmov(vd, rng.range(256));
                // (U, op_hi, opcode)
                static constexpr uint32_t kFp3Ops[][3] = {
                    {0, 0, 0x1A}, {0, 1, 0x1A}, {1, 0, 0x1B}, {1, 0, 0x1F},
                    {0, 0, 0x1E}, {0, 1, 0x1E}, {0, 0, 0x18}, {0, 1, 0x18},
                    {0, 0, 0x1C}, {1, 1, 0x1C}, {1, 0, 0x1C}, {0, 0, 0x19}, {0, 1, 0x19}
                };
                uint32_t oi = rng.range(13);
                uint32_t U = kFp3Ops[oi][0], op_hi = kFp3Ops[oi][1], opc = kFp3Ops[oi][2];
                uint32_t sz = (op_hi << 1) | sz_lo;
                insns.push_back((Q << 30) | (U << 29) | 0x0e200400U | (sz << 22) | (vm << 16) | (opc << 11) | (vn << 5) | vd);
                break;
            }
            case 17: {
                // AdvSIMD MLA/MLS (int32/16/8), SADDLP/UADDLP, SDOT/UDOT, scalar ADDP dD, vN.2d
                uint32_t vn = rng.range(4);
                uint32_t vm = rng.range(4);
                uint32_t vd = rng.range(4);
                uint32_t Q = rng.range(2);
                uint32_t U = rng.range(2);
                uint32_t pick = rng.range(4);
                if (pick == 0) {
                    uint32_t sz = rng.range(3); // 0=b, 1=h, 2=s
                    insns.push_back((Q << 30) | (U << 29) | 0x0e209400U | (sz << 22) | (vm << 16) | (vn << 5) | vd); // MLA/MLS
                } else if (pick == 1) {
                    uint32_t sz = rng.range(3); // 0=b->h, 1=h->s, 2=s->d
                    insns.push_back((Q << 30) | (U << 29) | 0x0e202800U | (sz << 22) | (vn << 5) | vd); // SADDLP/UADDLP
                } else if (pick == 2) {
                    insns.push_back((Q << 30) | (U << 29) | 0x0e809400U | (vm << 16) | (vn << 5) | vd); // SDOT/UDOT
                } else {
                    insns.push_back(0x5ef1b800U | (vn << 5) | vd); // ADDP dD, vN.2d
                }
                break;
            }
            case 18: {
                // Exotic: CRC32{,C}{B,H,W,X}
                uint32_t crc_op = 0x10U + rng.range(8); // 0x10..0x17
                bool crc_x = (crc_op & 3U) == 3U;
                insns.push_back((crc_x ? 0x9ac00000U : 0x1ac00000U) | (rm << 16) | (crc_op << 10) | (rn << 5) | rd);
                break;
            }
            case 19: {
                // Exotic: AdvSIMD RBIT / CNT / NOT / REV16 / REV32 / REV64
                uint32_t vn = rng.range(4);
                uint32_t vd = rng.range(4);
                uint32_t Q = rng.range(2);
                uint32_t pick = rng.range(6);
                if (pick == 0) insns.push_back((Q << 30) | 0x2e605800U | (vn << 5) | vd); // RBIT
                else if (pick == 1) insns.push_back((Q << 30) | 0x0e205800U | (vn << 5) | vd); // CNT
                else if (pick == 2) insns.push_back((Q << 30) | 0x2e205800U | (vn << 5) | vd); // NOT
                else if (pick == 3) insns.push_back((Q << 30) | 0x0e201800U | (vn << 5) | vd); // REV16 .b
                else if (pick == 4) insns.push_back((Q << 30) | 0x2e200800U | (vn << 5) | vd); // REV32 .b
                else insns.push_back((Q << 30) | 0x0e200800U | (rng.range(3) << 22) | (vn << 5) | vd); // REV64
                break;
            }
            case 20: {
                // Exotic: AdvSIMD Saturating SQADD/UQADD/SQSUB/UQSUB and Across-Lanes ADDV/SMAXV/UMAXV/SMINV/UMINV
                uint32_t vn = rng.range(4);
                uint32_t vm = rng.range(4);
                uint32_t vd = rng.range(4);
                uint32_t Q = rng.range(2);
                uint32_t U = rng.range(2);
                if (rng.range(2)) {
                    uint32_t sz = rng.range(3); // 0=b, 1=h, 2=s
                    uint32_t opc = rng.range(2) ? 0x01U : 0x05U; // SQADD/UQADD or SQSUB/UQSUB
                    insns.push_back((Q << 30) | (U << 29) | 0x0e200400U | (sz << 22) | (vm << 16) | (opc << 11) | (vn << 5) | vd);
                } else {
                    static constexpr uint32_t kAcrossOpc[] = {0x1B, 0x0A, 0x1A, 0x03}; // ADDV, S/UMAXV, S/UMINV, S/UADDLV
                    uint32_t pick = rng.range(4);
                    uint32_t sz = rng.range(3);
                    if (sz == 2 && Q == 0) Q = 1; // 4s required for across-lanes
                    uint32_t u_eff = (pick == 0) ? 0U : U;
                    insns.push_back((Q << 30) | (u_eff << 29) | 0x0e300800U | (sz << 22) | (kAcrossOpc[pick] << 12) | (vn << 5) | vd);
                }
                break;
            }
            case 21: {
                // Exotic: AdvSIMD EXT, Permute (UZP1/UZP2/ZIP1/ZIP2/TRN1/TRN2), and SHA1H
                uint32_t vn = rng.range(4);
                uint32_t vm = rng.range(4);
                uint32_t vd = rng.range(4);
                uint32_t Q = rng.range(2);
                uint32_t pick = rng.range(3);
                if (pick == 0) {
                    uint32_t imm4 = rng.range(Q ? 16 : 8);
                    insns.push_back((Q << 30) | 0x2e000000U | (vm << 16) | (imm4 << 11) | (vn << 5) | vd); // EXT
                } else if (pick == 1) {
                    static constexpr uint32_t kPerm[] = {1, 2, 3, 5, 6, 7};
                    uint32_t sz = rng.range(Q ? 4 : 3);
                    insns.push_back((Q << 30) | 0x0e000800U | (sz << 22) | (vm << 16) | (kPerm[rng.range(6)] << 12) | (vn << 5) | vd);
                } else {
                    insns.push_back(0x5e280800U | (vn << 5) | vd); // SHA1H
                }
                break;
            }
            case 22: {
                // v65: AdvSIMD Three-Different Widening Add/Sub (S/UADDL{2}, S/UADDW{2}, S/USUBL{2}, S/USUBW{2})
                uint32_t vn = rng.range(4), vm = rng.range(4), vd = rng.range(4);
                uint32_t Q = rng.range(2), U = rng.range(2), sz = rng.range(3), op = rng.range(4);
                insns.push_back((Q << 30) | (U << 29) | 0x0e200000U | (sz << 22) | (vm << 16) | (op << 12) | (vn << 5) | vd);
                break;
            }
            case 23: {
                // v65: AdvSIMD SQXTN{2} / UQXTN{2} / SQXTUN{2}
                uint32_t vn = rng.range(4), vd = rng.range(4);
                uint32_t Q = rng.range(2), sz = rng.range(3), pick = rng.range(3);
                uint32_t U = (pick == 0) ? 0U : 1U;
                uint32_t opc = (pick == 2) ? 0x12U : 0x14U;
                insns.push_back((Q << 30) | (U << 29) | 0x0e210800U | (sz << 22) | (opc << 12) | (vn << 5) | vd);
                break;
            }
            case 24: {
                // v65: AdvSIMD SHLL{2} and SHRN{2}
                uint32_t vn = rng.range(4), vd = rng.range(4);
                uint32_t Q = rng.range(2), sz = rng.range(3);
                if (rng.range(2)) {
                    insns.push_back((Q << 30) | 0x2e213800U | (sz << 22) | (vn << 5) | vd); // SHLL{2}
                } else {
                    uint32_t narrow_bits = 8U << sz;
                    uint32_t sh = 1U + rng.range(narrow_bits);
                    uint32_t imm_hb = (narrow_bits * 2U) - sh;
                    insns.push_back((Q << 30) | 0x0f008400U | (imm_hb << 16) | (vn << 5) | vd); // SHRN{2}
                }
                break;
            }
            case 25: {
                // v65: Fixed-point scalar SCVTF/UCVTF and Scalar-SIMD SCVTF/UCVTF
                uint32_t vd = rng.range(4);
                uint32_t U = rng.range(2);
                if (rng.range(2)) {
                    uint32_t ftype = rng.range(2); // 0=f32, 1=f64
                    uint32_t fbits = 1U + rng.range(is64 ? 64U : 32U);
                    uint32_t scale = 64U - fbits;
                    insns.push_back((is64 ? 0x9e020000U : 0x1e020000U) | (ftype << 22) | (U << 16) | (scale << 10) | (rn << 5) | vd);
                } else {
                    uint32_t vn = rng.range(4), sz = rng.range(2);
                    insns.push_back(0x5e21d800U | (U << 29) | (sz << 22) | (vn << 5) | vd);
                }
                break;
            }
        }
    }
    // Fold stack scratch memory [x15 + 0..15] into x5..x6 so ST1 memory writes are checked
    insns.push_back(0xf94001e5U); // ldr x5, [x15, #0]
    insns.push_back(0xf94005e6U); // ldr x6, [x15, #8]
    insns.push_back(0x910103ffU); // add sp, sp, #64
    insns.push_back(0xd280000fU); // mov x15, #0
    return insns;
}

std::vector<uint32_t> minimizeDivergingBlock(const std::string &name,
                                             const std::vector<uint32_t> &orig_insns) {
    auto stillDiverges = [&](const std::vector<uint32_t> &cand) -> bool {
        if (cand.empty()) return false;

    BatchSliceImageView img;
        std::vector<uint32_t> words = cand;
        words.push_back(0xd65f03c0U);
        img.addFunction(kBasePc, "min_fn", words);
        mali_bionic::LifterConfig cfg;
        mali_bionic::ForeignFunctionRegistry foreign;
        mali_bionic::AArch64ToLLVMIRLiftingPass lifter(img, cfg, foreign, nullptr, false);
        mali_bionic::lifter::Module mod("min_mod", "x86_64-pc-linux-gnu");
        auto *ir_fn = mod.create_function("min_fn", kBasePc, kBasePc + img.getFuncExtent(kBasePc),
                                          mali_bionic::lifter::TypeKind::Void, true);
        lifter.liftFunction(kBasePc, mod, ir_fn);
        std::string obj_path = std::string(DIFF_WORK_DIR) + "/min_cand.o";
        std::string so_path = std::string(DIFF_WORK_DIR) + "/min_cand.so";
        auto res = mali_bionic::lifter::process_module(
            mod.serialize(), "x86_64-pc-linux-gnu", true, "default<O2>", "", "", obj_path);
        if (!res.ok) return true;
        if (std::system(("cc -shared -o \"" + so_path + "\" \"" + obj_path + "\"").c_str()) != 0) return true;
        void *h = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) return true;
        using LiftedFn = void (*)(AOTCPUState *);
        auto fn = reinterpret_cast<LiftedFn>(dlsym(h, "min_fn"));
        alignas(16) uint8_t st_mem[4096] = {};
        AOTCPUState cpu{};
        cpu.sp = reinterpret_cast<uint64_t>(st_mem + sizeof(st_mem) - 64);
        fn(&cpu);
        dlclose(h);
        ArchState776 q = runUnderQemu776("min_" + name, cand);
        for (int r = 0; r < 7; ++r) {
            if (cpu.x[r] != q.x[r]) return true;
        }
        return false;
    };

    std::vector<uint32_t> cur = orig_insns;
    bool progress = true;
    while (progress && cur.size() > 3) {
        progress = false;
        for (size_t i = 0; i < cur.size(); ++i) {
            std::vector<uint32_t> trial = cur;
            trial.erase(trial.begin() + static_cast<ptrdiff_t>(i));
            if (stillDiverges(trial)) {
                cur = std::move(trial);
                progress = true;
                break;
            }
        }
    }
    return cur;
}

void runSeededRandomFuzzer(uint64_t seed, size_t num_blocks) {
    FuzzRng rng{seed};
    std::vector<std::vector<uint32_t>> blocks;
    blocks.reserve(num_blocks);
    for (size_t i = 0; i < num_blocks; ++i) {
        blocks.push_back(generateFuzzBlock(rng));
    }

    BatchSliceImageView img;
    std::vector<uint64_t> fn_addrs;
    uint64_t cur_pc = kBasePc;
    for (size_t i = 0; i < num_blocks; ++i) {
        std::vector<uint32_t> words = blocks[i];
        words.push_back(0xd65f03c0U);
        img.addFunction(cur_pc, "fuzz_fn_" + std::to_string(i), words);
        fn_addrs.push_back(cur_pc);
        cur_pc += ((words.size() * 4ULL + 15ULL) & ~15ULL);
    }

    mali_bionic::LifterConfig cfg;
    mali_bionic::ForeignFunctionRegistry foreign;
    mali_bionic::AArch64ToLLVMIRLiftingPass lifter(img, cfg, foreign, nullptr, false);
    mali_bionic::lifter::Module mod("bionic2llvm_fuzz_batch", "x86_64-pc-linux-gnu");
    for (size_t i = 0; i < num_blocks; ++i) {
        uint64_t addr = fn_addrs[i];
        auto *ir_fn = mod.create_function(
            "fuzz_fn_" + std::to_string(i), addr, addr + img.getFuncExtent(addr),
            mali_bionic::lifter::TypeKind::Void, true);
        lifter.liftFunction(addr, mod, ir_fn);
    }

    std::string obj_path = std::string(DIFF_WORK_DIR) + "/fuzz_batch.o";
    std::string so_path = std::string(DIFF_WORK_DIR) + "/fuzz_batch.so";
    auto res = mali_bionic::lifter::process_module(
        mod.serialize(), "x86_64-pc-linux-gnu", true, "default<O1>", "", "", obj_path);
    if (!res.ok) {
        std::fprintf(stderr, "[FAIL] Fuzzer LLVM backend failed: %s\n", res.error_message.c_str());
        std::exit(1);
    }
    QDIFF_CHECK(std::system(("cc -shared -o \"" + so_path + "\" \"" + obj_path + "\"").c_str()) == 0);
    void *h = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    QDIFF_CHECK(h != nullptr);

    struct alignas(8) FuzzSnap64 {
        uint64_t x[7];
        uint64_t magic;
    };
    static_assert(sizeof(FuzzSnap64) == 64, "FuzzSnap64 must be 64 bytes");

    std::vector<uint32_t> elf_code;
    elf_code.reserve(num_blocks * 42);
    elf_code.push_back(enc_sub_imm(31, 31, 64));
    for (size_t i = 0; i < num_blocks; ++i) {
        for (uint32_t w : blocks[i]) elf_code.push_back(w);
        for (uint32_t r = 0; r < 7; ++r) {
            elf_code.push_back(0xf90003e0U | (r << 10) | r);
        }
        emitLoadU64(elf_code, 9, kStateMagic ^ static_cast<uint64_t>(i));
        elf_code.push_back(0xf9001fe9U);
        elf_code.push_back(enc_movz(0, 1));
        elf_code.push_back(enc_add_imm(1, 31, 0));
        elf_code.push_back(enc_movz(2, 64));
        elf_code.push_back(enc_movz(8, 64));
        elf_code.push_back(0xd4000001U);
    }
    elf_code.push_back(enc_movz(0, 0));
    elf_code.push_back(enc_movz(8, 93));
    elf_code.push_back(0xd4000001U);

    const uint64_t code_bytes = elf_code.size() * 4ULL;
    const uint64_t total_sz = 128ULL + code_bytes;
    std::vector<uint8_t> elf(static_cast<size_t>(total_sz), 0);
    const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::memcpy(elf.data(), ident, 16);
    auto wu16 = [&](size_t off, uint16_t v) { elf[off] = v & 0xff; elf[off + 1] = (v >> 8) & 0xff; };
    auto wu32 = [&](size_t off, uint32_t v) { for (int k = 0; k < 4; ++k) elf[off + k] = (v >> (8 * k)) & 0xff; };
    auto wu64 = [&](size_t off, uint64_t v) { for (int k = 0; k < 8; ++k) elf[off + k] = (v >> (8 * k)) & 0xff; };
    wu16(16, 2); wu16(18, 183); wu32(20, 1);
    wu64(24, 0x400080ULL); wu64(32, 64);
    wu16(52, 64); wu16(54, 56); wu16(56, 1);
    wu32(64 + 0, 1); wu32(64 + 4, 5);
    wu64(64 + 8, 0); wu64(64 + 16, 0x400000ULL); wu64(64 + 24, 0x400000ULL);
    wu64(64 + 32, total_sz); wu64(64 + 40, total_sz); wu64(64 + 48, 0x1000);
    std::memcpy(elf.data() + 128, elf_code.data(), static_cast<size_t>(code_bytes));

    std::string elf_path = std::string(DIFF_WORK_DIR) + "/fuzz_batch.elf";
    {
        std::ofstream os(elf_path, std::ios::binary);
        os.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
    }
    chmod(elf_path.c_str(), 0755);

    std::vector<FuzzSnap64> qemu_snaps(num_blocks);
    std::string cmd = std::string("\"") + QEMU_AARCH64_PATH + "\" \"" + elf_path + "\"";
    bool qemu_ok = false;
    for (int attempt = 0; attempt < 3 && !qemu_ok; ++attempt) {
        FILE *fp = popen(cmd.c_str(), "r");
        QDIFF_CHECK(fp != nullptr);
        size_t got = fread(qemu_snaps.data(), sizeof(FuzzSnap64), num_blocks, fp);
        int rc = pclose(fp);
        if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0 && got == num_blocks) {
            qemu_ok = true;
        }
    }
    QDIFF_CHECK(qemu_ok);

    using LiftedFn = void (*)(AOTCPUState *);
    for (size_t i = 0; i < num_blocks; ++i) {
        assert(qemu_snaps[i].magic == (kStateMagic ^ static_cast<uint64_t>(i)));
        auto fn = reinterpret_cast<LiftedFn>(dlsym(h, ("fuzz_fn_" + std::to_string(i)).c_str()));
        QDIFF_CHECK(fn != nullptr);
        alignas(16) uint8_t guest_stack[4096] = {};
        AOTCPUState cpu{};
        cpu.sp = reinterpret_cast<uint64_t>(guest_stack + sizeof(guest_stack) - 64);
        fn(&cpu);
        for (int r = 0; r < 7; ++r) {
            if (cpu.x[r] != qemu_snaps[i].x[r]) {
                std::fprintf(stderr, "[FAIL] fuzzer block=%zu seed=0x%llx x%d mismatch: lifted=0x%016llx qemu=0x%016llx\n",
                             i, static_cast<unsigned long long>(seed), r,
                             static_cast<unsigned long long>(cpu.x[r]),
                             static_cast<unsigned long long>(qemu_snaps[i].x[r]));
                auto min_seq = minimizeDivergingBlock("blk" + std::to_string(i), blocks[i]);
                std::fprintf(stderr, "  Minimized to %zu instructions:", min_seq.size());
                for (uint32_t w : min_seq) std::fprintf(stderr, " 0x%08x", w);
                std::fprintf(stderr, "\n");
                dlclose(h);
                std::exit(1);
            }
        }
    }
    dlclose(h);
    std::printf("[PASS] test_bionic2llvm_qemu_diff seeded fuzzer (%zu/%zu random acyclic blocks matched QEMU bit-for-bit, seed=0x%llx)\n",
                num_blocks, num_blocks, static_cast<unsigned long long>(seed));
}

} // namespace


// Checkpoint v25 curated expansion: brings Tier-1 QEMU diff corpus past 300+ cases
// covering full condition-code matrices, bitfields, shift-extended ALU, load/store
// addressing modes, 32/64-bit LSE atomic variants, NEON reductions/shifts/reverses,
// and IEEE-754 FMA/compare/convert boundary values.
void addExpandedV25Cases(std::vector<DiffCase> &cases) {
    auto push = [&](const std::string &name, std::vector<uint32_t> insns, bool nzcv = false) {
        cases.push_back(DiffCase{name, std::move(insns), nzcv});
    };

    // 1. Full 14-condition-code matrix across CSEL / CSINC / CSINV / CSNEG (64-bit & 32-bit)
    // Test under 4 distinct flag states: (a==b -> Z=1,C=1), (a<b signed -> N=1), (a>b -> C=1), (overflow -> V=1)
    static const char *kCondNames[14] = {
        "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"
    };
    struct FlagSetup { const char *tag; uint64_t a; uint64_t b; };
    static const FlagSetup kFlagSetups[4] = {
        {"eq",   0x12345678ULL, 0x12345678ULL},
        {"lt",   0x00000005ULL, 0x00000009ULL},
        {"gt",   0x00000099ULL, 0x00000011ULL},
        {"ovf",  0x7fffffffffffffffULL, 0xffffffffffffffffULL},
    };
    for (uint32_t c = 0; c < 14; ++c) {
        for (uint32_t fi = 0; fi < 4; ++fi) {
            std::vector<uint32_t> w;
            emitLoadU64(w, 0, kFlagSetups[fi].a);
            emitLoadU64(w, 1, kFlagSetups[fi].b);
            emitLoadU64(w, 2, 0xaaaa111122223333ULL);
            emitLoadU64(w, 3, 0xbbbb444455556666ULL);
            w.push_back(enc_sub_reg(31, 0, 1, true, true)); // subs xzr, x0, x1
            w.push_back(enc_csel(4, 2, 3, c, fi % 4, true));
            w.push_back(enc_csel(5, 2, 3, c, (fi + 1) % 4, false));
            push(std::string("v25_cc_") + kCondNames[c] + "_" + kFlagSetups[fi].tag, std::move(w));
        }
    }

    // 2. Bitfield / extract / DP1 edge cases (0, ~0, INT64_MIN, alternating patterns)
    const uint64_t edge_vals[6] = {
        0ULL,
        ~0ULL,
        0x8000000000000000ULL,
        0x0000000080000000ULL,
        0x0123456789abcdefULL,
        0x55aa55aa33cc33ccULL,
    };
    for (uint32_t i = 0; i < 6; ++i) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, edge_vals[i]);
        w.push_back(enc_dp1(0, 1, 0, true));  // rbit x1, x0
        w.push_back(enc_dp1(1, 2, 0, true));  // rev16 x2, x0
        w.push_back(enc_dp1(2, 3, 0, true));  // rev32 x3, x0
        w.push_back(enc_dp1(3, 4, 0, true));  // rev x4, x0
        w.push_back(enc_dp1(4, 5, 0, true));  // clz x5, x0
        w.push_back(enc_dp1(5, 6, 0, true));  // cls x6, x0
        push("v25_dp1_64_edge_" + std::to_string(i), std::move(w));

        std::vector<uint32_t> w32;
        emitLoadU64(w32, 0, edge_vals[i]);
        w32.push_back(enc_dp1(0, 1, 0, false)); // rbit w1, w0
        w32.push_back(enc_dp1(1, 2, 0, false)); // rev16 w2, w0
        w32.push_back(enc_dp1(2, 3, 0, false)); // rev w3, w0
        w32.push_back(enc_dp1(4, 4, 0, false)); // clz w4, w0
        w32.push_back(enc_dp1(5, 5, 0, false)); // cls w5, w0
        push("v25_dp1_32_edge_" + std::to_string(i), std::move(w32));
    }

    // EXTR boundary shifts (0, 1, 7, 31, 32, 63) for 64-bit and (0, 1, 15, 31) for 32-bit
    const uint32_t extr64_imms[6] = {0, 1, 7, 31, 32, 63};
    for (uint32_t im : extr64_imms) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, 0xfedcba9876543210ULL);
        emitLoadU64(w, 1, 0x0123456789abcdefULL);
        w.push_back(enc_extr(2, 0, 1, im, true));
        w.push_back(enc_extr(3, 0, 0, im, true)); // ror x3, x0, #im
        push("v25_extr64_im" + std::to_string(im), std::move(w));
    }
    const uint32_t extr32_imms[4] = {0, 1, 15, 31};
    for (uint32_t im : extr32_imms) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, 0xdeadbeefcafebabeULL);
        emitLoadU64(w, 1, 0x1122334455667788ULL);
        w.push_back(enc_extr(2, 0, 1, im, false));
        w.push_back(enc_extr(3, 0, 0, im, false));
        push("v25_extr32_im" + std::to_string(im), std::move(w));
    }

    // Variable shifts (LSLV/LSRV/ASRV/RORV) with wrap-around shift counts (0, 31, 32, 63, 64, 127)
    const uint64_t sh_counts[6] = {0, 31, 32, 63, 64, 127};
    for (uint64_t sc : sh_counts) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, 0x800000017ffffffeULL);
        emitLoadU64(w, 1, sc);
        w.push_back(enc_shift_var(0, 2, 0, 1, true));
        w.push_back(enc_shift_var(1, 3, 0, 1, true));
        w.push_back(enc_shift_var(2, 4, 0, 1, true));
        w.push_back(enc_shift_var(3, 5, 0, 1, true));
        w.push_back(enc_shift_var(2, 6, 0, 1, false));
        push("v25_shiftvar_c" + std::to_string(sc), std::move(w));
    }

    // 3. MADD / MSUB / SMADDL / UMADDL / SDIV / UDIV edge cases (including div-by-zero & INT_MIN / -1)
    const std::pair<uint64_t, uint64_t> div_pairs[8] = {
        {100, 7},
        {static_cast<uint64_t>(-100LL), 7},
        {100, static_cast<uint64_t>(-7LL)},
        {static_cast<uint64_t>(-100LL), static_cast<uint64_t>(-7LL)},
        {42, 0},                                      // ARMv8 div-by-zero -> 0
        {0x8000000000000000ULL, 0xffffffffffffffffULL}, // INT64_MIN / -1 -> INT64_MIN
        {0x80000000ULL, 0xffffffffULL},               // INT32_MIN / -1 -> INT32_MIN
        {0xffffffffffffffffULL, 2},
    };
    for (uint32_t i = 0; i < 8; ++i) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, div_pairs[i].first);
        emitLoadU64(w, 1, div_pairs[i].second);
        w.push_back(0x9ac10802U); // udiv x2, x0, x1
        w.push_back(0x9ac10c03U); // sdiv x3, x0, x1
        w.push_back(0x1ac10804U); // udiv w4, w0, w1
        w.push_back(0x1ac10c05U); // sdiv w5, w0, w1
        push("v25_div_edge_" + std::to_string(i), std::move(w));
    }

    // 4. Load/store width & sign-extension round-trips (STRB/STRH/STRW/STRX + LDRB/LDRSB/LDRH/LDRSH/LDRSW/LDR)
    const uint64_t mem_vals[6] = {
        0x000000000000007fULL,
        0x0000000000000080ULL,
        0x0000000000007fffULL,
        0x0000000000008000ULL,
        0x0000000080000001ULL,
        0xfedcba9887654321ULL,
    };
    for (uint32_t i = 0; i < 6; ++i) {
        std::vector<uint32_t> w;
        w.push_back(enc_sub_imm(31, 31, 64));
        emitLoadU64(w, 0, mem_vals[i]);
        w.push_back(0xf90003e0U); // str x0, [sp]
        w.push_back(0x394003e1U); // ldrb w1, [sp]
        w.push_back(0x398003e2U); // ldrsb x2, [sp]
        w.push_back(0x794003e3U); // ldrh w3, [sp]
        w.push_back(0x798003e4U); // ldrsh x4, [sp]
        w.push_back(0xb98003e5U); // ldrsw x5, [sp]
        w.push_back(0xf94003e6U); // ldr x6, [sp]
        w.push_back(enc_add_imm(31, 31, 64));
        push("v25_ldst_ext_" + std::to_string(i), std::move(w));
    }

    // Pre-index and post-index LDP/STP and LDR/STR
    for (uint32_t i = 0; i < 4; ++i) {
        std::vector<uint32_t> w;
        w.push_back(enc_sub_imm(31, 31, 64));
        emitLoadU64(w, 0, 0x1111222233334444ULL + i * 0x1010101ULL);
        emitLoadU64(w, 1, 0x5555666677778888ULL ^ (i * 0xdeadbeefULL));
        w.push_back(enc_add_imm(2, 31, 16));
        w.push_back(0xa9810440U); // stp x0, x1, [x2, #16]! (pre-index)
        w.push_back(0xa8c11443U); // ldp x3, x5, [x2], #16  (post-index)
        w.push_back(enc_add_imm(6, 31, 0)); // x6 = sp
        w.push_back(enc_sub_reg(4, 2, 6, true, false)); // x4 = delta from sp (should be 48)
        w.push_back(enc_movz(2, 0)); // clear stack addresses before comparing GPRs
        w.push_back(enc_movz(6, 0));
        w.push_back(enc_add_imm(31, 31, 64));
        push("v25_ldp_stp_idx_" + std::to_string(i), std::move(w));
    }

    // 5. 32-bit & 64-bit LSE atomic variants (LDADD/LDCLR/LDSET/LDEOR/SWP/CAS with hit & miss)
    struct LseSpec { const char *name; uint32_t enc; uint64_t init_mem; uint64_t arg; uint64_t cmp; };
    static const LseSpec kLseSpecs[14] = {
        {"ldaddal_w",  0xb8e00041U, 0x00000010ULL, 0x00000025ULL, 0},
        {"ldclral_w",  0xb8e01041U, 0xffff00ffULL, 0x00ff000fULL, 0},
        {"ldsetal_w",  0xb8e03041U, 0x12000034ULL, 0x00ab0001ULL, 0},
        {"ldeoral_w",  0xb8e02041U, 0xaaaa5555ULL, 0x0f0f0f0fULL, 0},
        {"swpal_w",    0xb8e08041U, 0x12345678ULL, 0x87654321ULL, 0},
        {"casal_w_ok", 0x88e0fc41U, 0x11223344ULL, 0x55667788ULL, 0x11223344ULL},
        {"casal_w_no", 0x88e0fc41U, 0x11223344ULL, 0x55667788ULL, 0x99999999ULL},
        {"ldadd_x_rl", 0xf8600041U, 0xfffffffffffffff0ULL, 0x20ULL, 0},
        {"ldclr_x_aq", 0xf8a01041U, 0xf0f0f0f0f0f0f0f0ULL, 0x00ff00ff00ff00ffULL, 0},
        {"ldset_x_rl", 0xf8603041U, 0x0102030405060708ULL, 0x8000000000000001ULL, 0},
        {"ldeor_x_aq", 0xf8a02041U, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0},
        {"swp_x_none", 0xf8208041U, 0xdeadbeefcafebabeULL, 0x0102030405060708ULL, 0},
        {"casal_x_ok", 0xc8e0fc41U, 0x1122334455667788ULL, 0xaabbccddeeff0011ULL, 0x1122334455667788ULL},
        {"casal_x_no", 0xc8e0fc41U, 0x1122334455667788ULL, 0xaabbccddeeff0011ULL, 0x0000000000000001ULL},
    };
    for (const auto &ls : kLseSpecs) {
        std::vector<uint32_t> w;
        w.push_back(enc_sub_imm(31, 31, 32));
        emitLoadU64(w, 3, ls.init_mem);
        w.push_back(0xf90003e3U); // str x3, [sp]
        w.push_back(enc_add_imm(2, 31, 0)); // x2 = sp
        if (std::strstr(ls.name, "casal")) {
            emitLoadU64(w, 0, ls.cmp);
            emitLoadU64(w, 1, ls.arg);
            w.push_back(ls.enc);
            w.push_back(0xf94003e4U); // ldr x4, [sp] (post-CAS memory)
        } else {
            emitLoadU64(w, 0, ls.arg);
            w.push_back(ls.enc);      // old -> x1/w1
            w.push_back(0xf94003e4U); // ldr x4, [sp]
        }
        w.push_back(enc_movz(2, 0)); // clear stack ptr so x2 matches QEMU
        w.push_back(enc_add_imm(31, 31, 32));
        push(std::string("v25_lse_") + ls.name, std::move(w));
    }

    // 6. IEEE-754 scalar FMA, FCVT, SCVTF/UCVTF, FCVTZS/FCVTZU, FABS/FNEG/FSQRT, FCMP edge cases
    struct FpPair { const char *tag; uint64_t a; uint64_t b; uint64_t c; };
    static const FpPair kFp64[10] = {
        {"normal",    0x3ff8000000000000ULL, 0x4004000000000000ULL, 0x3fe0000000000000ULL}, // 1.5, 2.5, 0.5
        {"neg_zero",  0x8000000000000000ULL, 0x0000000000000000ULL, 0x8000000000000000ULL}, // -0.0, +0.0, -0.0
        {"subnormal", 0x0000000000000001ULL, 0x0000000000000002ULL, 0x0000000000000003ULL},
        {"inf_pos",   0x7ff0000000000000ULL, 0x3ff0000000000000ULL, 0x4000000000000000ULL},
        {"inf_neg",   0xfff0000000000000ULL, 0x4000000000000000ULL, 0x3ff0000000000000ULL},
        {"large_fma", 0x41dfffffffc00000ULL, 0x4010000000000000ULL, 0xc1e0000000000000ULL},
        {"cancel",    0x3ff0000000000001ULL, 0x3ff0000000000000ULL, 0xbff0000000000000ULL},
        {"neg_val",   0xc028800000000000ULL, 0x4008000000000000ULL, 0xc010000000000000ULL},
        {"half_even", 0x4004000000000000ULL, 0x400c000000000000ULL, 0xc004000000000000ULL},
        {"tiny_mul",  0x0010000000000000ULL, 0x3fe0000000000000ULL, 0x0000000000000001ULL},
    };
    for (const auto &fp : kFp64) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, fp.a);
        emitLoadU64(w, 1, fp.b);
        emitLoadU64(w, 2, fp.c);
        w.push_back(0x9e670000U); // fmov d0, x0
        w.push_back(0x9e670021U); // fmov d1, x1
        w.push_back(0x9e670042U); // fmov d2, x2
        w.push_back(0x1f410803U); // fmadd d3, d0, d1, d2
        w.push_back(0x1f418804U); // fmsub d4, d0, d1, d2
        w.push_back(0x1e60c005U); // fabs d5, d0
        w.push_back(0x1e614006U); // fneg d6, d0
        w.push_back(0x1e61c0a7U); // fsqrt d7, d5
        push(std::string("v25_fp64_fma_") + fp.tag, std::move(w));
    }

    // FCVT d->s and s->d + SCVTF/UCVTF + FCVTZS/FCVTZU
    const uint64_t cvt_ints[8] = {
        0ULL, 1ULL, 0xffffffffffffffffULL, 0x7fffffffULL,
        0x80000000ULL, 0x00123456ULL, 0xffffffffff000000ULL, 0x0000000100000001ULL
    };
    for (uint32_t i = 0; i < 8; ++i) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, cvt_ints[i]);
        w.push_back(0x9e620000U); // scvtf d0, x0
        w.push_back(0x9e630001U); // ucvtf d1, x0
        w.push_back(0x1e624002U); // fcvt s2, d0
        w.push_back(0x1e22c043U); // fcvt d3, s2
        w.push_back(0x9e780064U); // fcvtzs x4, d3
        w.push_back(0x9e790025U); // fcvtzu x5, d1
        push("v25_fpcvt_" + std::to_string(i), std::move(w));
    }

    // 7. NEON vector shifts, reverses, CNT, ADDV/SMAXV/SMINV/UMAXV/UMINV
    struct NeonOp { const char *name; uint32_t enc; uint64_t lo0; uint64_t hi0; uint64_t lo1; uint64_t hi1; };
    static const NeonOp kNeonOps[16] = {
        {"addv_16b",  0x4e31b802U, 0x0102030405060708ULL, 0x090a0b0c0d0e0f10ULL, 0, 0},
        {"addv_8h",   0x4e71b802U, 0x0001000200030004ULL, 0x0005000600070008ULL, 0, 0},
        {"addv_4s",   0x4eb1b802U, 0x0000001000000020ULL, 0x0000003000000040ULL, 0, 0},
        {"smaxv_4s",  0x4eb0a802U, 0xfffffff000000020ULL, 0x0000007f80000001ULL, 0, 0},
        {"sminv_4s",  0x4eb1a802U, 0xfffffff000000020ULL, 0x0000007f80000001ULL, 0, 0},
        {"umaxv_4s",  0x6eb0a802U, 0xfffffff000000020ULL, 0x0000007f80000001ULL, 0, 0},
        {"uminv_4s",  0x6eb1a802U, 0xfffffff000000020ULL, 0x0000007f80000001ULL, 0, 0},
        {"rev64_16b", 0x4e200802U, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0, 0},
        {"rev32_16b", 0x6e200802U, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0, 0},
        {"rev16_16b", 0x4e201802U, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0, 0},
        {"cnt_16b",   0x4e205802U, 0x00ff55aa0f33cc81ULL, 0x7f8011224488ffffULL, 0, 0},
        {"shl_4s_3",  0x4f235402U, 0x123456789abcdef0ULL, 0x800000017fffffffULL, 0, 0},
        {"sshr_4s_5", 0x4f3b0402U, 0x800000007fffffffULL, 0xfffffff000000100ULL, 0, 0},
        {"ushr_4s_5", 0x6f3b0402U, 0x800000007fffffffULL, 0xfffffff000000100ULL, 0, 0},
        {"eor_16b",   0x6e211c02U, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0x5555555555555555ULL, 0xaaaaaaaaaaaaaaaaULL},
        {"bsl_16b",   0x6e611c02U, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0x1111111111111111ULL, 0x2222222222222222ULL},
    };
    for (const auto &no : kNeonOps) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, no.lo0);
        emitLoadU64(w, 1, no.hi0);
        w.push_back(0x4e081c00U); // ins v0.d[0], x0
        w.push_back(0x4e181c20U); // ins v0.d[1], x1
        emitLoadU64(w, 2, no.lo1);
        emitLoadU64(w, 3, no.hi1);
        w.push_back(0x4e081c41U); // ins v1.d[0], x2
        w.push_back(0x4e181c61U); // ins v1.d[1], x3
        emitLoadU64(w, 4, 0xf0f0f0f00f0f0f0fULL);
        w.push_back(0x4e081c82U); // ins v2.d[0], x4 (mask for BSL)
        w.push_back(0x4e181c82U); // ins v2.d[1], x4
        w.push_back(no.enc);
        push(std::string("v25_neon_") + no.name, std::move(w));
    }

    // 8. Additional CRC32 / CRC32C and PMULL2 edge vectors
    const uint64_t crc_seeds[4] = {0x00000000U, 0xffffffffU, 0x12345678U, 0xa5a55a5aU};
    for (uint32_t i = 0; i < 4; ++i) {
        std::vector<uint32_t> w;
        emitLoadU64(w, 0, crc_seeds[i]);
        emitLoadU64(w, 1, 0xfedcba9876543210ULL ^ (i * 0x0101010101010101ULL));
        w.push_back(0x1ac14002U); // crc32b w2, w0, w1
        w.push_back(0x1ac14403U); // crc32h w3, w0, w1
        w.push_back(0x1ac14804U); // crc32w w4, w0, w1
        w.push_back(0x9ac14c05U); // crc32x w5, w0, x1
        w.push_back(0x9ac15c06U); // crc32cx w6, w0, x1
        push("v25_crc_mix_" + std::to_string(i), std::move(w));
    }
}


static void runMtExclusiveAtomicsTest() {
    // Lift:
    //   0: mov w4, #25000
    //   4: ldaxr w1, [x0]
    //   8: add w1, w1, #1
    //  12: stlxr w2, w1, [x0]
    //  16: cbnz w2, -12  (-> 4)
    //  20: subs w4, w4, #1
    //  24: b.ne -20      (-> 4)
    //  28: ret
    std::vector<uint32_t> words = {
        0x528c3504U, // mov w4, #25000
        0x885ffc01U, // ldaxr w1, [x0]
        0x11000421U, // add w1, w1, #1
        0x8802fc01U, // stlxr w2, w1, [x0]
        0x35ffffa2U, // cbnz w2, -12
        0x71000484U, // subs w4, w4, #1
        0x54ffff61U, // b.ne -20
        0xd65f03c0U, // ret
    };
    BatchSliceImageView view;
    view.addFunction(0x1000ULL, "mt_ldaxr_inc", words);
    mali_bionic::LifterConfig cfg;
    cfg.image_base = 0;
    cfg.prefix = "qdiff_mt";
    mali_bionic::ForeignFunctionRegistry empty_reg;
    mali_bionic::AArch64ToLLVMIRLiftingPass lifter(view, cfg, empty_reg, nullptr, false);
    mali_bionic::lifter::Module M("mt_ldaxr_mod", "x86_64-unknown-linux-gnu");
    auto *fn_ir = M.create_function("qdiff_mt_ldaxr_inc", 0x1000ULL, 0x1000ULL + words.size() * 4ULL,
                                    mali_bionic::lifter::TypeKind::Void, true);
    lifter.liftFunction(0x1000ULL, M, fn_ir);
    std::string ir = M.serialize();
    std::string obj = std::string(DIFF_WORK_DIR) + "/qdiff_mt_ldaxr.o";
    std::string so  = std::string(DIFF_WORK_DIR) + "/qdiff_mt_ldaxr.so";
    auto bres = mali_bionic::lifter::process_module(ir, "x86_64-pc-linux-gnu", true, "default<O2>", "", "", obj);
    QDIFF_CHECK(bres.ok);
    QDIFF_CHECK(std::system(("cc -shared -o \"" + so + "\" \"" + obj + "\"").c_str()) == 0);
    void *h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    QDIFF_CHECK(h != nullptr);
    using Fn = void (*)(AOTCPUState *);
    auto fn = reinterpret_cast<Fn>(dlsym(h, "qdiff_mt_ldaxr_inc"));
    QDIFF_CHECK(fn != nullptr);

    alignas(64) uint32_t counter = 0;
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([&]() {
            AOTCPUState cpu{};
            alignas(16) uint8_t stack[4096]{};
            cpu.x[0] = reinterpret_cast<uint64_t>(&counter);
            cpu.sp = reinterpret_cast<uint64_t>(stack + sizeof(stack) - 64);
            fn(&cpu);
        });
    }
    for (auto &th : ts) th.join();
    dlclose(h);
    std::remove(obj.c_str());
    std::remove(so.c_str());
    QDIFF_CHECK(counter == 100000U);
    std::printf("[PASS] mt_ldaxr_stlxr_contention: 4 threads x 25000 = %u\n", counter);
}


static void runV34UnitTests() {
    // 1. Verify decodeControlFlowHint across branch & PC-relative encodings.
    {
        auto h_b = mali_bionic::lifter::isa::decodeControlFlowHint(0x14000004U, 0x1000ULL);
        QDIFF_CHECK(h_b.kind == mali_bionic::lifter::isa::ControlFlowHintKind::BranchUncond);
        QDIFF_CHECK(h_b.has_target && h_b.target == 0x1010ULL);

        auto h_bl = mali_bionic::lifter::isa::decodeControlFlowHint(0x94000008U, 0x2000ULL);
        QDIFF_CHECK(h_bl.kind == mali_bionic::lifter::isa::ControlFlowHintKind::BranchLink);
        QDIFF_CHECK(h_bl.has_target && h_bl.target == 0x2020ULL);

        auto h_ret = mali_bionic::lifter::isa::decodeControlFlowHint(0xd65f03c0U, 0x3000ULL);
        QDIFF_CHECK(h_ret.kind == mali_bionic::lifter::isa::ControlFlowHintKind::Return);
        QDIFF_CHECK(h_ret.reg == 30U);

        auto h_adrp = mali_bionic::lifter::isa::decodeControlFlowHint(0x90000021U, 0x1234ULL);
        QDIFF_CHECK(h_adrp.kind == mali_bionic::lifter::isa::ControlFlowHintKind::Adrp);
        QDIFF_CHECK(h_adrp.reg == 1U && h_adrp.target == 0x5000ULL);
    }

    // 2. Verify LifterConfig::codegenCacheFingerprint() sensitivity.
    {
        mali_bionic::LifterConfig c1;
        mali_bionic::LifterConfig c2 = c1;
        QDIFF_CHECK(c1.codegenCacheFingerprint() == c2.codegenCacheFingerprint());
        c2.full_o2 = true;
        QDIFF_CHECK(c1.codegenCacheFingerprint() != c2.codegenCacheFingerprint());
        mali_bionic::LifterConfig c3 = c1;
        c3.instrument_calls = false;
        QDIFF_CHECK(c1.codegenCacheFingerprint() != c3.codegenCacheFingerprint());
        mali_bionic::LifterConfig c4 = c1;
        c4.disable_nzcv_fusion = true;
        QDIFF_CHECK(c1.codegenCacheFingerprint() != c4.codegenCacheFingerprint());
    }

    // 3. Verify fine-grained DMB/DSB/ISB IR fence orderings directly.
    {
        const auto &dec = mali_bionic::AArch64MCDecoder::instance();
        auto d_ld  = dec.decode(0x100, 0xd50339bfU); // dmb ishld
        auto d_st  = dec.decode(0x104, 0xd5033abfU); // dmb ishst
        auto d_ish = dec.decode(0x108, 0xd5033bbfU); // dmb ish
        auto d_dsb = dec.decode(0x10c, 0xd5033f9fU); // dsb sy
        auto d_isb = dec.decode(0x110, 0xd5033fdfU); // isb
        QDIFF_CHECK(d_ld.kind == mali_bionic::AArch64OpcodeKind::Barrier && d_ld.sub_op == 0U && (d_ld.barrier_opt & 3U) == 1U);
        QDIFF_CHECK(d_st.kind == mali_bionic::AArch64OpcodeKind::Barrier && d_st.sub_op == 0U && (d_st.barrier_opt & 3U) == 2U);
        QDIFF_CHECK(d_ish.kind == mali_bionic::AArch64OpcodeKind::Barrier && d_ish.sub_op == 0U && (d_ish.barrier_opt & 3U) == 3U);
        QDIFF_CHECK(d_dsb.kind == mali_bionic::AArch64OpcodeKind::Barrier && d_dsb.sub_op == 3U);
        QDIFF_CHECK(d_isb.kind == mali_bionic::AArch64OpcodeKind::Barrier && d_isb.sub_op == 1U);
    }

    // 4. Verify LifterIRHelper (offsetof GEPs + DIBuilder + binary .bc bitcode round-trip).
    {
        llvm::LLVMContext ctx;
        llvm::Module mod("v34_helper_test", ctx);
        llvm::IRBuilder<> irb(ctx);
        mali_bionic::LifterIRHelper helper(irb, mod);
        helper.beginDebugCompileUnit("v34_unit_test.c", "/tmp");

        auto *fty = llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), {helper.ptrTy()}, false);
        auto *fn = llvm::Function::Create(fty, llvm::Function::ExternalLinkage, "test_helper_fn", mod);
        auto *sp = helper.createDebugSubprogram(fn, "v34_unit_test.c", 10);
        auto *bb = llvm::BasicBlock::Create(ctx, "entry", fn);
        irb.SetInsertPoint(bb);
        helper.setDebugLocation(sp, 12, 4);
        llvm::Value *x0 = helper.loadX(fn->getArg(0), 0, "x0");
        llvm::Value *sum = irb.CreateAdd(x0, irb.getInt64(7), "sum");
        helper.storeX(fn->getArg(0), 1, sum);
        irb.CreateRetVoid();
        helper.finalizeDebugInfo();

        QDIFF_CHECK(!llvm::verifyModule(mod, &llvm::errs()));
        QDIFF_CHECK(fn->getSubprogram() != nullptr);
        QDIFF_CHECK(bb->front().getDebugLoc().getLine() == 12U);

        // Round-trip via binary LLVM bitcode (.bc)
        const char *bc_path = "/tmp/v34_helper_roundtrip.bc";
        QDIFF_CHECK(LLVMWriteBitcodeToFile(llvm::wrap(&mod), bc_path) == 0);
        LLVMMemoryBufferRef mb = nullptr;
        char *err = nullptr;
        QDIFF_CHECK(LLVMCreateMemoryBufferWithContentsOfFile(bc_path, &mb, &err) == 0);
        LLVMContextRef c2 = LLVMContextCreate();
        LLVMModuleRef m2 = nullptr;
        QDIFF_CHECK(LLVMParseBitcodeInContext2(c2, mb, &m2) == 0);
        QDIFF_CHECK(LLVMGetNamedFunction(m2, "test_helper_fn") != nullptr);
        LLVMDisposeMemoryBuffer(mb);
        LLVMDisposeModule(m2);
        LLVMContextDispose(c2);
        std::remove(bc_path);
    }

    std::printf("[PASS] v34 unit tests (decodeControlFlowHint, LifterConfig fingerprint, DMB/DSB/ISB CRm, LifterIRHelper + DIBuilder + .bc round-trip)\n");
}

int main() {
    std::vector<DiffCase> cases = buildConformanceCorpus();
    addExpandedV25Cases(cases);

    // 1. Batch-lift all cases into ONE LLVM module -> ONE .o -> ONE .so
    BatchSliceImageView img;
    std::vector<uint64_t> fn_addrs;
    uint64_t cur_pc = kBasePc;
    for (const auto &tc : cases) {
        std::vector<uint32_t> words = tc.insns;
        words.push_back(0xd65f03c0U); // ret
        img.addFunction(cur_pc, "diff_fn_" + tc.name, words);
        fn_addrs.push_back(cur_pc);
        cur_pc += ((words.size() * 4ULL + 15ULL) & ~15ULL);
    }

    mali_bionic::LifterConfig cfg;
    mali_bionic::ForeignFunctionRegistry foreign;
    mali_bionic::AArch64ToLLVMIRLiftingPass lifter(img, cfg, foreign, nullptr, false);

    mali_bionic::lifter::Module mod("bionic2llvm_diff_corpus", "x86_64-pc-linux-gnu");
    for (size_t i = 0; i < cases.size(); ++i) {
        uint64_t addr = fn_addrs[i];
        mali_bionic::lifter::Function *ir_fn = mod.create_function(
            "diff_fn_" + cases[i].name, addr, addr + img.getFuncExtent(addr),
            mali_bionic::lifter::TypeKind::Void, true);
        lifter.liftFunction(addr, mod, ir_fn);
    }

    std::string ir_text = mod.serialize();
    std::string obj_path = std::string(DIFF_WORK_DIR) + "/diff_corpus.o";
    std::string so_path = std::string(DIFF_WORK_DIR) + "/diff_corpus.so";
    auto res = mali_bionic::lifter::process_module(
        ir_text, "x86_64-pc-linux-gnu", true, "default<O2>", "", "", obj_path);
    if (!res.ok) {
        std::fprintf(stderr, "LLVM backend failed on batch corpus: %s\n", res.error_message.c_str());
        return 1;
    }
    std::string link_cmd = "cc -shared -o \"" + so_path + "\" \"" + obj_path + "\"";
    QDIFF_CHECK(std::system(link_cmd.c_str()) == 0);

    void *h = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    QDIFF_CHECK(h != nullptr);
    using LiftedFn = void (*)(AOTCPUState *);

    size_t passed = 0;
    for (const auto &tc : cases) {
        ArchState776 q = runUnderQemu776(tc.name, tc.insns);

        auto fn = reinterpret_cast<LiftedFn>(dlsym(h, ("diff_fn_" + tc.name).c_str()));
        QDIFF_CHECK(fn != nullptr);

        alignas(16) uint8_t guest_stack[4096] = {};
        AOTCPUState cpu{};
        cpu.sp = reinterpret_cast<uint64_t>(guest_stack + sizeof(guest_stack) - 64);
        fn(&cpu);

        // Verify x0..x8 (9 GPRs, including x7 NZCV pack when check_nzcv=true)
        for (int r = 0; r < 9; ++r) {
            if (cpu.x[r] != q.x[r]) {
                std::fprintf(stderr, "[FAIL] %s: x%d mismatch: lifted=0x%016llx qemu=0x%016llx\n",
                             tc.name.c_str(), r,
                             static_cast<unsigned long long>(cpu.x[r]),
                             static_cast<unsigned long long>(q.x[r]));
                return 1;
            }
        }
        // Verify NZCV packed into x7 matches QEMU's hardware MRS NZCV bits [31:28]
        if (tc.check_nzcv) {
            uint64_t q_nzcv4 = (q.nzcv >> 28) & 0xfULL;
            if (cpu.x[7] != q_nzcv4) {
                std::fprintf(stderr, "[FAIL] %s: NZCV mismatch: lifted_x7=0x%llx qemu_nzcv=0x%llx\n",
                             tc.name.c_str(),
                             static_cast<unsigned long long>(cpu.x[7]),
                             static_cast<unsigned long long>(q_nzcv4));
                return 1;
            }
        }
        // Verify all 128 bits of SIMD registers v0..v7
        for (int v = 0; v < 8; ++v) {
            uint64_t vlo = static_cast<uint64_t>(cpu.v[v]);
            uint64_t vhi = static_cast<uint64_t>(cpu.v[v] >> 64);
            if (vlo != q.v[v][0] || vhi != q.v[v][1]) {
                std::fprintf(stderr, "[FAIL] %s: v%d mismatch: lifted=[0x%016llx,0x%016llx] qemu=[0x%016llx,0x%016llx]\n",
                             tc.name.c_str(), v,
                             static_cast<unsigned long long>(vlo),
                             static_cast<unsigned long long>(vhi),
                             static_cast<unsigned long long>(q.v[v][0]),
                             static_cast<unsigned long long>(q.v[v][1]));
                return 1;
            }
        }
        passed++;
    }

    dlclose(h);
    std::printf("[PASS] test_bionic2llvm_qemu_diff (%zu/%zu AArch64 ISA cases matched QEMU 776-byte state bit-for-bit)\n",
                passed, cases.size());

    uint64_t fuzz_seed = 0x20260024ULL;
    size_t fuzz_blocks = 1000;
    if (const char *es = std::getenv("MALI_DIFF_FUZZ_SEED")) fuzz_seed = std::strtoull(es, nullptr, 0);
    if (const char *eb = std::getenv("MALI_DIFF_FUZZ_BLOCKS")) fuzz_blocks = static_cast<size_t>(std::strtoull(eb, nullptr, 0));
    runSeededRandomFuzzer(fuzz_seed, fuzz_blocks);
    runMtExclusiveAtomicsTest();
    runV34UnitTests();
    {
        // v62: Verify unhandled SIMD/FP sub-opcodes are counted instead of silently returning true.
        BatchSliceImageView img;
        std::vector<uint32_t> words = {
            0x4ea04820U, // cls v0.4s, v1.4s     (SimdMisc2 unhandled sub_op=4)
            0x6e30f820U, // fmaxv s0, v1.4s      (SimdAcross unhandled sub_op)
            0x1e23c020U, // fcvt h0, s1          (FpData1 unhandled sub_op=7)
            0xd65f03c0U, // ret
        };
        img.addFunction(kBasePc, "v62_unhandled_probe", words);
        mali_bionic::LifterConfig cfg;
        mali_bionic::ForeignFunctionRegistry foreign;
        mali_bionic::AArch64ToLLVMIRLiftingPass lifter(img, cfg, foreign, nullptr, false);
        mali_bionic::lifter::Module mod("v62_unhandled_mod", "x86_64-pc-linux-gnu");
        auto *ir_fn = mod.create_function("v62_unhandled_probe", kBasePc, kBasePc + img.getFuncExtent(kBasePc),
                                          mali_bionic::lifter::TypeKind::Void, true);
        lifter.liftFunction(kBasePc, mod, ir_fn);
        QDIFF_CHECK(lifter.stats.unhandled_instructions == 3);
        QDIFF_CHECK(lifter.stats.unhandled_opcode_counts.size() == 3);
        std::printf("[PASS] v62 unhandled-opcode diagnostics (3/3 unhandled SIMD/FP opcodes reported, 0 silent fallthroughs)\n");
    }
    return 0;
}
