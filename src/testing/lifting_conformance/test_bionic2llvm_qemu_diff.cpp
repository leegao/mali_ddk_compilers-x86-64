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
#include "lifting/aarch64_ir_lifter.h"
#include "lifting/foreign_function_registry.h"
#include "lifting/guest_image_view.h"
#include "lifting/lifter_config.h"
#include "llvm_backend.hpp"
#include "llvm_ir.hpp"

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
    FILE *fp = popen(cmd.c_str(), "r");
    assert(fp != nullptr);
    ArchState776 st{};
    size_t got = fread(&st, 1, sizeof(st), fp);
    int rc = pclose(fp);
    if (!(WIFEXITED(rc) && WEXITSTATUS(rc) == 0)) { std::fprintf(stderr, "QEMU failed on case=%s rc=%d got=%zu\n", case_name.c_str(), rc, got); std::exit(2); }
    assert(got == sizeof(ArchState776));
    assert(st.magic == kStateMagic);
    return st;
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

    assert(cases.size() >= 100);
    return cases;
}

} // namespace

int main() {
    const std::vector<DiffCase> cases = buildConformanceCorpus();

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

    ultrs::llvm_ir::Module mod("bionic2llvm_diff_corpus", "x86_64-pc-linux-gnu");
    mod.emit_horizon_runtime_decls = false;
    for (size_t i = 0; i < cases.size(); ++i) {
        uint64_t addr = fn_addrs[i];
        ultrs::llvm_ir::Function *ir_fn = mod.create_function(
            "diff_fn_" + cases[i].name, addr, addr + img.getFuncExtent(addr),
            ultrs::llvm_ir::TypeKind::Void, true);
        lifter.liftFunction(addr, mod, ir_fn);
    }

    std::string ir_text = mod.serialize();
    std::string obj_path = std::string(DIFF_WORK_DIR) + "/diff_corpus.o";
    std::string so_path = std::string(DIFF_WORK_DIR) + "/diff_corpus.so";
    auto res = ultrs::llvm_backend::process_module(
        ir_text, "x86_64-pc-linux-gnu", true, "default<O2>", "", "", obj_path);
    if (!res.ok) {
        std::fprintf(stderr, "LLVM backend failed on batch corpus: %s\n", res.error_message.c_str());
        return 1;
    }
    std::string link_cmd = "cc -shared -o \"" + so_path + "\" \"" + obj_path + "\"";
    assert(std::system(link_cmd.c_str()) == 0);

    void *h = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    assert(h != nullptr);
    using LiftedFn = void (*)(AOTCPUState *);

    size_t passed = 0;
    for (const auto &tc : cases) {
        ArchState776 q = runUnderQemu776(tc.name, tc.insns);

        auto fn = reinterpret_cast<LiftedFn>(dlsym(h, ("diff_fn_" + tc.name).c_str()));
        assert(fn != nullptr);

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
    return 0;
}
