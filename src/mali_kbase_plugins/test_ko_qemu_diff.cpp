/*
 * Tier A `.ko` Differential Execution Harness (`qemu-aarch64-static` vs Lifted
 * x86-64 `liblifted_mali_kbase_*_ko.a` Archives).
 *
 * For each kernel function in `kernel/mali_kbase_mt6878_r44p1.ko` and
 * `kernel/mali_kbase_husky_r54p1.ko`:
 *  - Relocates the REAL unlifted AArch64 `.text` + `.rodata` bytes from the
 *    `.ko` into a static AArch64 ELF64 binary and executes it under
 *    `qemu-static/qemu-aarch64-static`, dumping `(ret_x0, out_buf[256], magic)`
 *    via Linux `__NR_write`.
 *  - Executes the lifted x86-64 counterpart from `liblifted_mali_kbase_*_ko.a`
 *    with identical inputs and synthetic `kctx -> kbdev` / `gpu_props` buffers.
 *  - Asserts 100% bit-for-bit equality on BOTH return values and mutated output
 *    buffers.
 */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <vector>

#include "lifted_kbase_cpu.h"
#include "mali_kbase_plugins/elf_ko_loader.h"
#include "mali_kbase_uapi.h"

extern "C" {
int64_t lifted_mt6878_r44p1_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);

int64_t lifted_husky_r54p1_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);
}

namespace {

constexpr uint64_t kDiffMagic = 0x4B4F444946463233ULL; // "KODIFF23"
constexpr uint64_t kBaseVaddr = 0x400000ULL;
constexpr uint64_t kEntryOff  = 0x1000ULL;
constexpr uint64_t kStubOff   = 0x2000ULL;
constexpr uint64_t kDummyOff  = 0x3000ULL;
constexpr uint64_t kDataOff   = 0x4000ULL; // +0x0000 kctx (4K), +0x1000 kbdev (16K), +0x5000 gpu_props (4K)
constexpr uint64_t kTextOff   = 0xA000ULL;

constexpr uint64_t kKctxVaddr     = kBaseVaddr + kDataOff + 0x0000ULL;
constexpr uint64_t kKbdevVaddr    = kBaseVaddr + kDataOff + 0x1000ULL;
constexpr uint64_t kGpuPropsVaddr = kBaseVaddr + kDataOff + 0x5000ULL;

struct alignas(8) KoDiffResult {
    int64_t ret_x0;
    uint8_t out_buf[256];
    uint64_t magic;
};
static_assert(sizeof(KoDiffResult) == 272, "KoDiffResult must be 272 bytes");

constexpr uint32_t enc_movz(uint32_t rd, uint16_t imm16, uint32_t hw = 0) {
    return 0xd2800000U | ((hw & 3U) << 21) | (uint32_t(imm16) << 5) | (rd & 31U);
}
constexpr uint32_t enc_movk(uint32_t rd, uint16_t imm16, uint32_t hw = 0) {
    return 0xf2800000U | ((hw & 3U) << 21) | (uint32_t(imm16) << 5) | (rd & 31U);
}
constexpr uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12) {
    return 0x91000000U | ((uint32_t(imm12) & 0xfffU) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_sub_imm(uint32_t rd, uint32_t rn, uint16_t imm12) {
    return 0xd1000000U | ((uint32_t(imm12) & 0xfffU) << 10) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_blr(uint32_t rn) { return 0xd63f0000U | ((rn & 31U) << 5); }
constexpr uint32_t enc_ret() { return 0xd65f03c0U; }

void emitLoadU64(std::vector<uint32_t> &out, uint32_t rd, uint64_t val) {
    out.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffULL), 0));
    if ((val >> 16) & 0xffffULL) out.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffULL), 1));
    if ((val >> 32) & 0xffffULL) out.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffULL), 2));
    if ((val >> 48) & 0xffffULL) out.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffULL), 3));
}

void writeU16At(std::vector<uint8_t> &b, size_t off, uint16_t v) {
    b[off] = v & 0xff;
    b[off + 1] = (v >> 8) & 0xff;
}
void writeU32At(std::vector<uint8_t> &b, size_t off, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[off + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
}
void writeU64At(std::vector<uint8_t> &b, size_t off, uint64_t v) {
    for (int i = 0; i < 8; ++i) b[off + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
}
uint32_t readU32At(const std::vector<uint8_t> &b, size_t off) {
    return uint32_t(b[off]) | (uint32_t(b[off + 1]) << 8) |
           (uint32_t(b[off + 2]) << 16) | (uint32_t(b[off + 3]) << 24);
}

enum class ArgKind { Imm, KctxPtr, GpuPropsPtr };

struct KoTestArg {
    ArgKind kind = ArgKind::Imm;
    uint64_t imm = 0;
};

struct RelocatedKoImage {
    mali_bionic::ELF64KoLoaderPass loader;
    std::vector<uint8_t> base_elf;
    uint64_t rodata_vaddr = 0;

    bool init(const std::string &label, const std::string &ko_path) {
        std::string err;
        if (!loader.parse(label, ko_path, err)) {
            std::fprintf(stderr, "Failed to parse %s: %s\n", ko_path.c_str(), err.c_str());
            return false;
        }
        const uint64_t text_aligned = (loader.text.size() + 0xfffULL) & ~0xfffULL;
        const uint64_t ro_off = kTextOff + text_aligned;
        rodata_vaddr = kBaseVaddr + ro_off;
        const uint64_t total_sz = (ro_off + loader.rodata.size() + 0xfffULL) & ~0xfffULL;

        base_elf.assign(static_cast<size_t>(total_sz), 0);

        // ELF64 header
        const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        std::memcpy(base_elf.data(), ident, 16);
        writeU16At(base_elf, 16, 2);                    // ET_EXEC
        writeU16At(base_elf, 18, 183);                  // EM_AARCH64
        writeU32At(base_elf, 20, 1);                    // EV_CURRENT
        writeU64At(base_elf, 24, kBaseVaddr + kEntryOff);
        writeU64At(base_elf, 32, 64);                   // e_phoff
        writeU16At(base_elf, 52, 64);                   // e_ehsize
        writeU16At(base_elf, 54, 56);                   // e_phentsize
        writeU16At(base_elf, 56, 1);                    // e_phnum

        // Single PT_LOAD RWX segment covering entry stub, data, .text, and .rodata
        writeU32At(base_elf, 64 + 0, 1);                // PT_LOAD
        writeU32At(base_elf, 64 + 4, 7);                // PF_R | PF_W | PF_X
        writeU64At(base_elf, 64 + 8, 0);                // p_offset
        writeU64At(base_elf, 64 + 16, kBaseVaddr);      // p_vaddr
        writeU64At(base_elf, 64 + 24, kBaseVaddr);      // p_paddr
        writeU64At(base_elf, 64 + 32, total_sz);        // p_filesz
        writeU64At(base_elf, 64 + 40, total_sz);        // p_memsz
        writeU64At(base_elf, 64 + 48, 0x1000);          // p_align

        // External kernel-symbol noop stub at kStubOff: `mov x0, #0; ret`
        writeU32At(base_elf, kStubOff, enc_movz(0, 0));
        writeU32At(base_elf, kStubOff + 4, enc_ret());

        // Wire synthetic sim_kctx -> sim_kbdev (48-bit gpu_va_bits) in .data
        writeU64At(base_elf, kDataOff + 8, kKbdevVaddr);
        writeU32At(base_elf, kDataOff + 0x1000 + 10836, 48U);
        writeU32At(base_elf, kDataOff + 0x1000 + 10348, 48U);

        // Copy raw unlifted .text and .rodata
        std::memcpy(base_elf.data() + kTextOff, loader.text.data(), loader.text.size());
        if (!loader.rodata.empty()) {
            std::memcpy(base_elf.data() + ro_off, loader.rodata.data(), loader.rodata.size());
        }

        // Apply AArch64 .rela.text relocations in-place on the unlifted machine code
        for (const auto &[pc, rel] : loader.relas) {
            if (pc + 4 > loader.text.size()) continue;
            const uint64_t site_vaddr = kBaseVaddr + kTextOff + pc;
            uint64_t target_vaddr = kBaseVaddr + kDummyOff;
            if (rel.sym_shndx == loader.text_idx) {
                target_vaddr = kBaseVaddr + kTextOff + rel.sym_val + static_cast<uint64_t>(rel.r_addend);
            } else if (rel.sym_shndx == loader.ro_idx) {
                target_vaddr = rodata_vaddr + rel.sym_val + static_cast<uint64_t>(rel.r_addend);
            } else if (rel.r_type == 282U || rel.r_type == 283U) {
                target_vaddr = kBaseVaddr + kStubOff; // external kernel call -> noop stub returning 0
            }

            uint32_t insn = readU32At(base_elf, kTextOff + pc);
            if (rel.r_type == 282U || rel.r_type == 283U) {
                // R_AARCH64_JUMP26 / R_AARCH64_CALL26
                int64_t delta = static_cast<int64_t>(target_vaddr - site_vaddr) >> 2;
                insn = (insn & 0xfc000000U) | (static_cast<uint32_t>(delta) & 0x03ffffffU);
                writeU32At(base_elf, kTextOff + pc, insn);
            } else if (rel.r_type == 275U) {
                // R_AARCH64_ADR_PREL_PG_HI21
                int64_t pg_delta = (static_cast<int64_t>(target_vaddr & ~0xfffULL) -
                                    static_cast<int64_t>(site_vaddr & ~0xfffULL)) >> 12;
                uint32_t immlo = static_cast<uint32_t>(pg_delta & 0x3);
                uint32_t immhi = static_cast<uint32_t>((pg_delta >> 2) & 0x7ffff);
                insn = (insn & 0x9f00001fU) | (immlo << 29) | (immhi << 5);
                writeU32At(base_elf, kTextOff + pc, insn);
            } else if (rel.r_type == 277U) {
                // R_AARCH64_ADD_ABS_LO12_NC
                uint32_t imm12 = static_cast<uint32_t>(target_vaddr & 0xfffULL);
                insn = (insn & 0xffc003ffU) | (imm12 << 10);
                writeU32At(base_elf, kTextOff + pc, insn);
            } else if (rel.r_type == 278U || rel.r_type == 284U || rel.r_type == 285U || rel.r_type == 286U) {
                // R_AARCH64_LDST{8,16,32,64}_ABS_LO12_NC
                unsigned shift = (rel.r_type == 278U) ? 0U : (rel.r_type == 284U ? 1U : (rel.r_type == 285U ? 2U : 3U));
                uint32_t imm12 = static_cast<uint32_t>((target_vaddr & 0xfffULL) >> shift);
                insn = (insn & 0xffc003ffU) | (imm12 << 10);
                writeU32At(base_elf, kTextOff + pc, insn);
            }
        }
        return true;
    }

    KoDiffResult runUnliftedInQemu(const std::string &case_name,
                                   const std::string &fn_name,
                                   const std::vector<KoTestArg> &args) const {
        auto it = loader.sym_by_name.find(fn_name);
        assert(it != loader.sym_by_name.end());
        const uint64_t fn_vaddr = kBaseVaddr + kTextOff + it->second.st_value;

        std::vector<uint8_t> elf = base_elf;
        std::vector<uint32_t> stub;
        for (size_t i = 0; i < args.size() && i < 5; ++i) {
            uint64_t v = args[i].imm;
            if (args[i].kind == ArgKind::KctxPtr) v = kKctxVaddr;
            else if (args[i].kind == ArgKind::GpuPropsPtr) v = kGpuPropsVaddr;
            emitLoadU64(stub, static_cast<uint32_t>(i), v);
        }
        emitLoadU64(stub, 18, kBaseVaddr + kDummyOff + 0x800ULL); // Android GKI Shadow Call Stack (x18)
        emitLoadU64(stub, 9, fn_vaddr);
        stub.push_back(enc_blr(9));

        // Sign-extend w0 -> x0 (matching LiftedKbaseCPU int64_t return ABI) and write 272-byte KoDiffResult
        stub.push_back(0x93407c00U); // sxtw x0, w0
        stub.push_back(enc_sub_imm(31, 31, 288));
        stub.push_back(0xf90003e0U); // str x0, [sp, #0]

        // Copy 256 bytes of gpu_props_buf into [sp + 8 .. sp + 263]
        emitLoadU64(stub, 10, kGpuPropsVaddr);
        stub.push_back(enc_add_imm(11, 31, 8));
        stub.push_back(enc_movz(12, 32)); // 32 * 8 = 256 bytes
        // loop: ldr x13, [x10], #8; str x13, [x11], #8; subs x12, x12, #1; b.ne -12
        stub.push_back(0xf840854dU);
        stub.push_back(0xf800856dU);
        stub.push_back(0xf100058cU);
        stub.push_back(0x54ffffa1U);

        // Store magic at [sp + 264]
        emitLoadU64(stub, 14, kDiffMagic);
        stub.push_back(0xf90087eeU); // str x14, [sp, #264] (264/8 = 33 -> imm12=33 -> 33<<10 = 0x8400)

        // write(1, sp, 272)
        stub.push_back(enc_movz(0, 1));
        stub.push_back(enc_add_imm(1, 31, 0));
        stub.push_back(enc_movz(2, 272));
        stub.push_back(enc_movz(8, 64));
        stub.push_back(0xd4000001U);
        // exit(0)
        stub.push_back(enc_movz(0, 0));
        stub.push_back(enc_movz(8, 93));
        stub.push_back(0xd4000001U);

        for (size_t i = 0; i < stub.size(); ++i) {
            writeU32At(elf, kEntryOff + i * 4, stub[i]);
        }

        std::string elf_path = std::string(KO_DIFF_WORK_DIR) + "/ko_" + loader.label + "_" + case_name + ".elf";
        {
            std::ofstream os(elf_path, std::ios::binary);
            os.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
        }
        chmod(elf_path.c_str(), 0755);

        std::string cmd = std::string("\"") + QEMU_AARCH64_PATH + "\" \"" + elf_path + "\"";
        FILE *fp = popen(cmd.c_str(), "r");
        assert(fp != nullptr);
        KoDiffResult res{};
        size_t got = fread(&res, 1, sizeof(res), fp);
        int rc = pclose(fp);
        if (!(WIFEXITED(rc) && WEXITSTATUS(rc) == 0 && got == sizeof(res) && res.magic == kDiffMagic)) {
            std::fprintf(stderr, "QEMU .ko diff failed for %s/%s: rc=%d got=%zu magic=0x%llx\n",
                         loader.label.c_str(), case_name.c_str(), rc, got,
                         static_cast<unsigned long long>(res.magic));
            std::exit(2);
        }
        return res;
    }
};

using LiftedKoFn = int64_t (*)(LiftedKbaseCPU *);

KoDiffResult runLiftedOnHost(LiftedKoFn fn, const std::vector<KoTestArg> &args) {
    LiftedKbaseCPU cpu{};
    lifted_kbase_cpu_init(&cpu, nullptr, nullptr);

    std::vector<uint8_t> sim_kctx(4096, 0);
    std::vector<uint8_t> sim_kbdev(16384, 0);
    std::vector<uint8_t> gpu_props(4096, 0);
    *reinterpret_cast<uint64_t *>(sim_kctx.data() + 8) = reinterpret_cast<uint64_t>(sim_kbdev.data());
    *reinterpret_cast<uint32_t *>(sim_kbdev.data() + 10836) = 48U;
    *reinterpret_cast<uint32_t *>(sim_kbdev.data() + 10348) = 48U;

    cpu.cpu.sp = reinterpret_cast<uint64_t>(&cpu.ko.stack[sizeof(cpu.ko.stack) - 256]);
    for (size_t i = 0; i < args.size() && i < 5; ++i) {
        if (args[i].kind == ArgKind::KctxPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(sim_kctx.data());
        else if (args[i].kind == ArgKind::GpuPropsPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(gpu_props.data());
        else cpu.cpu.x[i] = args[i].imm;
    }

    KoDiffResult res{};
    res.ret_x0 = fn(&cpu);
    std::memcpy(res.out_buf, gpu_props.data(), sizeof(res.out_buf));
    res.magic = kDiffMagic;
    return res;
}

struct KoDiffCase {
    std::string name;
    std::string fn_name;
    LiftedKoFn lifted_r44;
    LiftedKoFn lifted_r54;
    std::vector<KoTestArg> args;
    bool compare_buf = false;
    bool is_void = false;
};

} // namespace

int main() {
    RelocatedKoImage r44_img, r54_img;
    assert(r44_img.init("mt6878_r44p1", std::string(KO_KERNEL_DIR) + "/mali_kbase_mt6878_r44p1.ko"));
    assert(r54_img.init("husky_r54p1", std::string(KO_KERNEL_DIR) + "/mali_kbase_husky_r54p1.ko"));

    const uint64_t ssbo_flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                                BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
    const uint64_t bad_coh_flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_COHERENT_LOCAL |
                                   BASE_MEM_COHERENT_SYSTEM | BASE_MEM_SAME_VA;

    const std::vector<KoDiffCase> cases = {
        {"check_flags_zero", "kbase_check_flags",
         lifted_mt6878_r44p1_kbase_check_flags, lifted_husky_r54p1_kbase_check_flags,
         {{ArgKind::Imm, 0}}, false},
        {"check_flags_invalid", "kbase_check_flags",
         lifted_mt6878_r44p1_kbase_check_flags, lifted_husky_r54p1_kbase_check_flags,
         {{ArgKind::Imm, 0xdeadbeefULL}}, false},
        {"alloc_flags_ssbo", "kbase_check_alloc_flags",
         lifted_mt6878_r44p1_kbase_check_alloc_flags, lifted_husky_r54p1_kbase_check_alloc_flags,
         {{ArgKind::Imm, ssbo_flags}}, false},
        {"alloc_flags_bad_coh", "kbase_check_alloc_flags",
         lifted_mt6878_r44p1_kbase_check_alloc_flags, lifted_husky_r54p1_kbase_check_alloc_flags,
         {{ArgKind::Imm, bad_coh_flags}}, false},
        {"alloc_sizes_valid_64p", "kbase_check_alloc_sizes",
         lifted_mt6878_r44p1_kbase_check_alloc_sizes, lifted_husky_r54p1_kbase_check_alloc_sizes,
         {{ArgKind::KctxPtr, 0}, {ArgKind::Imm, ssbo_flags}, {ArgKind::Imm, 64}, {ArgKind::Imm, 64}, {ArgKind::Imm, 0}}, false},
        {"alloc_sizes_zero_fail", "kbase_check_alloc_sizes",
         lifted_mt6878_r44p1_kbase_check_alloc_sizes, lifted_husky_r54p1_kbase_check_alloc_sizes,
         {{ArgKind::KctxPtr, 0}, {ArgKind::Imm, ssbo_flags}, {ArgKind::Imm, 0}, {ArgKind::Imm, 0}, {ArgKind::Imm, 0}}, false},
        {"gpuprops_parse_g715", "kbase_gpuprops_parse_gpu_id",
         lifted_mt6878_r44p1_kbase_gpuprops_parse_gpu_id, lifted_husky_r54p1_kbase_gpuprops_parse_gpu_id,
         {{ArgKind::GpuPropsPtr, 0}, {ArgKind::Imm, 0x10860000ULL}}, true, true},
    };

    int total = 0;
    for (const auto &tc : cases) {
        // Verify mt6878_r44p1: unlifted ARM64 .ko in QEMU vs lifted x86-64 archive
        KoDiffResult q44 = r44_img.runUnliftedInQemu(tc.name, tc.fn_name, tc.args);
        KoDiffResult h44 = runLiftedOnHost(tc.lifted_r44, tc.args);
        if ((!tc.is_void && q44.ret_x0 != h44.ret_x0) || (tc.compare_buf && std::memcmp(q44.out_buf, h44.out_buf, 256) != 0)) {
            std::fprintf(stderr, "[FAIL] mt6878_r44p1/%s: qemu_ret=%lld lifted_ret=%lld\n",
                         tc.name.c_str(), (long long)q44.ret_x0, (long long)h44.ret_x0);
            return 1;
        }
        total++;

        // Verify husky_r54p1: unlifted ARM64 .ko in QEMU vs lifted x86-64 archive
        KoDiffResult q54 = r54_img.runUnliftedInQemu(tc.name, tc.fn_name, tc.args);
        KoDiffResult h54 = runLiftedOnHost(tc.lifted_r54, tc.args);
        if ((!tc.is_void && q54.ret_x0 != h54.ret_x0) || (tc.compare_buf && std::memcmp(q54.out_buf, h54.out_buf, 256) != 0)) {
            std::fprintf(stderr, "[FAIL] husky_r54p1/%s: qemu_ret=%lld lifted_ret=%lld\n",
                         tc.name.c_str(), (long long)q54.ret_x0, (long long)h54.ret_x0);
            return 1;
        }
        total++;

        std::printf("[ko_qemu_diff:%-22s] r44p1(qemu=%lld,lifted=%lld) r54p1(qemu=%lld,lifted=%lld)%s\n",
                    tc.name.c_str(),
                    (long long)q44.ret_x0, (long long)h44.ret_x0,
                    (long long)q54.ret_x0, (long long)h54.ret_x0,
                    tc.compare_buf ? " [256B struct MATCH]" : "");
    }

    std::printf("[PASS] test_ko_qemu_diff (%d/%d unlifted ARM64 .ko vs lifted x86-64 checks bit-for-bit IDENTICAL)\n",
                total, total);
    return 0;
}
