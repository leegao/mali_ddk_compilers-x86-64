/*
 * Generic `bionic2llvm` Differential Testing Harness (`qemu-aarch64-static` vs
 * Lifted x86-64 Native Execution).
 *
 * For each self-contained AArch64 micro-program:
 *  - Emits a minimal static AArch64 ELF64 binary (appending `mov x8, #93; svc #0`
 *    so `w0 & 0xff` becomes the process exit code) and executes it under
 *    `qemu-static/qemu-aarch64-static`.
 *  - Lifts the exact same AArch64 instruction words through
 *    `AArch64ToLLVMIRLiftingPass` -> LLVM-21 x86-64 object -> shared library ->
 *    `dlopen` on the host CPU with a fresh `AOTCPUState` + guest stack.
 *  - Asserts bit-for-bit equality between QEMU's result and the lifted x86-64 result.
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

class RawAArch64SliceImageView final : public mali_bionic::AArch64GuestImageView {
public:
    RawAArch64SliceImageView(std::string name, std::vector<uint32_t> insns)
        : name_(std::move(name)), insns_(std::move(insns)) {}

    uint32_t readInsn(uint64_t pc) const override {
        if (pc < kBasePc || ((pc - kBasePc) & 3ULL) != 0) return 0;
        size_t idx = static_cast<size_t>((pc - kBasePc) >> 2);
        return idx < insns_.size() ? insns_[idx] : 0;
    }

    uint64_t getFuncExtent(uint64_t faddr) const override {
        return faddr == kBasePc ? insns_.size() * 4ULL : 0;
    }

    uint64_t findFuncStart(uint64_t addr) const override {
        if (addr >= kBasePc && addr < kBasePc + insns_.size() * 4ULL) return kBasePc;
        return 0;
    }

    std::string getFuncName(uint64_t faddr) const override {
        return faddr == kBasePc ? name_ : "";
    }

    std::vector<uint64_t> detectJumpTable(
        uint64_t, uint64_t, uint64_t,
        const std::vector<uint64_t> &,
        const std::map<uint64_t, std::vector<uint64_t>> &) const override {
        return {};
    }

private:
    std::string name_;
    std::vector<uint32_t> insns_;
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

int runUnderQemu(const std::string &case_name, const std::vector<uint32_t> &fn_insns) {
    // Strip trailing `ret` (0xd65f03c0) and append Linux AArch64 `exit(x0)`: mov x8, #93; svc #0
    std::vector<uint32_t> prog = fn_insns;
    if (!prog.empty() && prog.back() == 0xd65f03c0U) {
        prog.pop_back();
    }
    prog.push_back(0xd2800ba8U); // mov x8, #93 (__NR_exit)
    prog.push_back(0xd4000001U); // svc #0

    constexpr uint64_t ehdr_sz = 64;
    constexpr uint64_t phdr_sz = 56;
    constexpr uint64_t vaddr = 0x400000ULL;
    const uint64_t entry = vaddr + ehdr_sz + phdr_sz;
    const uint64_t filesz = ehdr_sz + phdr_sz + prog.size() * 4ULL;

    std::vector<uint8_t> elf;
    elf.reserve(static_cast<size_t>(filesz));
    const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    elf.insert(elf.end(), ident, ident + 16);
    writeU16(elf, 2);       // ET_EXEC
    writeU16(elf, 183);     // EM_AARCH64
    writeU32(elf, 1);       // EV_CURRENT
    writeU64(elf, entry);   // e_entry
    writeU64(elf, ehdr_sz); // e_phoff
    writeU64(elf, 0);       // e_shoff
    writeU32(elf, 0);       // e_flags
    writeU16(elf, ehdr_sz); // e_ehsize
    writeU16(elf, phdr_sz); // e_phentsize
    writeU16(elf, 1);       // e_phnum
    writeU16(elf, 0);
    writeU16(elf, 0);
    writeU16(elf, 0);

    writeU32(elf, 1);       // PT_LOAD
    writeU32(elf, 5);       // PF_R | PF_X
    writeU64(elf, 0);       // p_offset
    writeU64(elf, vaddr);   // p_vaddr
    writeU64(elf, vaddr);   // p_paddr
    writeU64(elf, filesz);  // p_filesz
    writeU64(elf, filesz);  // p_memsz
    writeU64(elf, 0x1000);  // p_align

    for (uint32_t w : prog) writeU32(elf, w);

    std::string elf_path = std::string(DIFF_WORK_DIR) + "/qemu_" + case_name + ".elf";
    {
        std::ofstream os(elf_path, std::ios::binary);
        os.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
    }
    chmod(elf_path.c_str(), 0755);

    std::string cmd = std::string("\"") + QEMU_AARCH64_PATH + "\" \"" + elf_path + "\"";
    int status = std::system(cmd.c_str());
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

int runLiftedOnHost(const std::string &case_name, const std::vector<uint32_t> &fn_insns) {
    std::string fn_sym = "diff_fn_" + case_name;
    RawAArch64SliceImageView img(fn_sym, fn_insns);
    mali_bionic::LifterConfig cfg;
    mali_bionic::ForeignFunctionRegistry foreign;
    mali_bionic::AArch64ToLLVMIRLiftingPass lifter(img, cfg, foreign, nullptr, false);

    ultrs::llvm_ir::Module mod("diff_" + case_name, "x86_64-pc-linux-gnu");
    mod.emit_horizon_runtime_decls = false;
    ultrs::llvm_ir::Function *ir_fn = mod.create_function(
        fn_sym, kBasePc, kBasePc + fn_insns.size() * 4ULL,
        ultrs::llvm_ir::TypeKind::Void, true);
    lifter.liftFunction(kBasePc, mod, ir_fn);
    std::string ir_text = mod.serialize();

    std::string obj_path = std::string(DIFF_WORK_DIR) + "/lifted_" + case_name + ".o";
    std::string so_path = std::string(DIFF_WORK_DIR) + "/lifted_" + case_name + ".so";
    auto res = ultrs::llvm_backend::process_module(
        ir_text, "x86_64-pc-linux-gnu", true, "default<O2>", "", "", obj_path);
    if (!res.ok) {
        std::fprintf(stderr, "LLVM backend failed for %s: %s\n", case_name.c_str(), res.error_message.c_str());
        assert(false);
    }

    std::string link_cmd = "cc -shared -o \"" + so_path + "\" \"" + obj_path + "\"";
    assert(std::system(link_cmd.c_str()) == 0);

    void *h = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    assert(h != nullptr);
    using LiftedFn = void (*)(AOTCPUState *);
    auto fn = reinterpret_cast<LiftedFn>(dlsym(h, fn_sym.c_str()));
    assert(fn != nullptr);

    alignas(16) uint8_t guest_stack[4096] = {};
    AOTCPUState cpu = {};
    cpu.sp = reinterpret_cast<uint64_t>(guest_stack + sizeof(guest_stack) - 64);
    fn(&cpu);
    int ret = static_cast<int>(cpu.x[0] & 0xffULL);
    dlclose(h);
    return ret;
}

struct DiffCase {
    std::string name;
    std::vector<uint32_t> insns;
    int expected;
};

} // namespace

int main() {
    const std::vector<DiffCase> cases = {
        {
            "alu_add_sub_mul",
            {
                0xd2800141U, // mov x1, #10
                0xd28000e2U, // mov x2, #7
                0x9b027c20U, // mul x0, x1, x2   -> 70
                0x91003c00U, // add x0, x0, #15  -> 85
                0xd1002800U, // sub x0, x0, #10  -> 75
                0xd65f03c0U, // ret
            },
            75
        },
        {
            "loop_sum_1_to_10",
            {
                0xd2800000U, // mov x0, #0       (sum)
                0xd2800141U, // mov x1, #10      (counter)
                0x8b010000U, // add x0, x0, x1   (loop:)
                0xf1000421U, // subs x1, x1, #1
                0x54ffffc1U, // b.ne -8          (back to add)
                0xd65f03c0U, // ret              -> 55
            },
            55
        },
        {
            "stack_stp_ldp",
            {
                0xd28002a1U, // mov x1, #21
                0xd2800422U, // mov x2, #33
                0xa9bf0be1U, // stp x1, x2, [sp, #-16]!
                0xd2800001U, // mov x1, #0
                0xd2800002U, // mov x2, #0
                0xa8c10be1U, // ldp x1, x2, [sp], #16
                0x8b020020U, // add x0, x1, x2   -> 54
                0xd65f03c0U, // ret
            },
            54
        },
        {
            "udiv_msub_mod",
            {
                0xd2801921U, // mov x1, #201
                0xd2800222U, // mov x2, #17
                0x9ac20823U, // udiv x3, x1, x2  -> 11
                0x9b028460U, // msub x0, x3, x2, x1 -> 201 - 187 = 14
                0xd65f03c0U, // ret
            },
            14
        },
        {
            "csel_and_shifts",
            {
                0xd2800101U, // mov x1, #8
                0xd2800062U, // mov x2, #3
                0xeb02003fU, // cmp x1, x2       (8 > 3)
                0xd2800263U, // mov x3, #19
                0xd2800c64U, // mov x4, #99
                0x9a84c060U, // csel x0, x3, x4, gt -> 19
                0xd37ef400U, // lsl x0, x0, #2   -> 76
                0xd65f03c0U, // ret
            },
            76
        },
    };

    for (const auto &tc : cases) {
        int q_rc = runUnderQemu(tc.name, tc.insns);
        int h_rc = runLiftedOnHost(tc.name, tc.insns);
        std::printf("[diff:%-18s] qemu=%d lifted_x86_64=%d expected=%d\n",
                    tc.name.c_str(), q_rc, h_rc, tc.expected);
        assert(q_rc == tc.expected);
        assert(h_rc == q_rc);
    }

    std::printf("[PASS] test_bionic2llvm_qemu_diff (%zu/%zu AArch64 cases matched QEMU bit-for-bit)\n",
                cases.size(), cases.size());
    return 0;
}
