#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "mali_kbase_plugins/elf_ko_loader.hpp"
#include "lifting/foreign_function_registry.hpp"
#include "mali_kbase_plugins/ko_lifter.hpp"
#include "mali_kbase_plugins/ko_lifter_plugin.hpp"
#include "lifted_kbase_cpu.h"
static_assert(sizeof(((LiftedKbaseCPU*)nullptr)->ko.dummy_global_page) >= 4096,
              "dummy_global_page must be >= 4 KiB");
static_assert(offsetof(LiftedKbaseCPU, ko.dummy_global_page) > offsetof(LiftedKbaseCPU, ko.shim_hook),
              "dummy_global_page must not precede shim_hook");

namespace {

void appendU16(std::vector<uint8_t> &buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
}

void appendU32(std::vector<uint8_t> &buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
}

void appendU64(std::vector<uint8_t> &buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
}

void appendS64(std::vector<uint8_t> &buf, int64_t v) {
    appendU64(buf, static_cast<uint64_t>(v));
}

// Synthesizes a self-contained AArch64 ELF64 ET_REL (.ko) exercising:
//   - CMP / CSET (inline SSA NZCV flags)
//   - ADRP + ADD (R_AARCH64_ADD_ABS_LO12_NC) referencing .rodata
//   - ADRP referencing kernel global `_totalram_pages`
//   - MRS X2, SP_EL0 (kernel sysreg read)
//   - BL __kmalloc (R_AARCH64_CALL26 foreign kernel shim dispatch)
//   - ARMv8.1 LSE STADD / CAS (decoded via AArch64MCDecoder -> atomicrmw / cmpxchg)
//   - RET
std::string writeRichSyntheticKo(const std::string &path) {
    std::vector<uint8_t> text;
    // 0x00: cmp w0, #1          -> 0x7100041f
    appendU32(text, 0x7100041fU);
    // 0x04: cset w0, eq         -> 0x1a9f17e0
    appendU32(text, 0x1a9f17e0U);
    // 0x08: adrp x1, 0          -> 0x90000001 (reloc -> .rodata + 0)
    appendU32(text, 0x90000001U);
    // 0x0c: add x1, x1, #0      -> 0x91000021 (reloc R_AARCH64_ADD_ABS_LO12_NC = 277)
    appendU32(text, 0x91000021U);
    // 0x10: adrp x3, 0          -> 0x90000003 (reloc -> _totalram_pages)
    appendU32(text, 0x90000003U);
    // 0x14: mrs x2, sp_el0      -> 0xd5384102
    appendU32(text, 0xd5384102U);
    // 0x18: bl 0                -> 0x94000000 (reloc R_AARCH64_CALL26 -> __kmalloc)
    appendU32(text, 0x94000000U);
    // 0x1c: stadd x1, [x3]      -> 0xf821007f (ARMv8.1 LSE atomicrmw add)
    appendU32(text, 0xf821007fU);
    // 0x20: cas x1, x2, [x3]    -> 0xc8a17c62 (ARMv8.1 LSE cmpxchg)
    appendU32(text, 0xc8a17c62U);
    // 0x24: ret                 -> 0xd65f03c0
    appendU32(text, 0xd65f03c0U);

    // .rodata: 16 bytes split at offset 8 by symbol boundary
    std::vector<uint8_t> rodata(16, 0);
    rodata[0] = 0x11;
    rodata[8] = 0x22;

    // .shstrtab
    std::string shstrtab_s;
    shstrtab_s.push_back('\0');
    const uint32_t off_sh_text = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".text"; shstrtab_s.push_back('\0');
    const uint32_t off_sh_rodata = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".rodata"; shstrtab_s.push_back('\0');
    const uint32_t off_sh_symtab = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".symtab"; shstrtab_s.push_back('\0');
    const uint32_t off_sh_strtab = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".strtab"; shstrtab_s.push_back('\0');
    const uint32_t off_sh_rela = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".rela.text"; shstrtab_s.push_back('\0');
    const uint32_t off_sh_shstrtab = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".shstrtab"; shstrtab_s.push_back('\0');

    // .strtab
    std::string strtab_s;
    strtab_s.push_back('\0');
    const uint32_t off_sym_fn = static_cast<uint32_t>(strtab_s.size());
    strtab_s += "kbase_check_flags"; strtab_s.push_back('\0');
    const uint32_t off_sym_ro = static_cast<uint32_t>(strtab_s.size());
    strtab_s += "ro_table_a"; strtab_s.push_back('\0');
    const uint32_t off_sym_ram = static_cast<uint32_t>(strtab_s.size());
    strtab_s += "_totalram_pages"; strtab_s.push_back('\0');
    const uint32_t off_sym_kmalloc = static_cast<uint32_t>(strtab_s.size());
    strtab_s += "__kmalloc"; strtab_s.push_back('\0');

    // .symtab (5 Elf64_Sym entries x 24 bytes)
    std::vector<uint8_t> symtab;
    auto pushSym = [&](uint32_t name, uint8_t info, uint16_t shndx, uint64_t val, uint64_t sz) {
        appendU32(symtab, name);
        symtab.push_back(info);
        symtab.push_back(0);
        appendU16(symtab, shndx);
        appendU64(symtab, val);
        appendU64(symtab, sz);
    };
    pushSym(0, 0, 0, 0, 0);                                       // 0: STN_UNDEF
    pushSym(off_sym_fn, (1U << 4) | 2U, 1, 0, text.size());       // 1: kbase_check_flags (.text)
    pushSym(off_sym_ro, (1U << 4) | 1U, 2, 0, 8);                 // 2: ro_table_a (.rodata)
    pushSym(off_sym_ram, (1U << 4) | 1U, 0, 0, 0);                // 3: _totalram_pages (SHN_UNDEF)
    pushSym(off_sym_kmalloc, (1U << 4) | 2U, 0, 0, 0);            // 4: __kmalloc (SHN_UNDEF)

    // .rela.text (4 Elf64_Rela entries x 24 bytes)
    std::vector<uint8_t> rela;
    auto pushRela = [&](uint64_t r_offset, uint32_t r_sym, uint32_t r_type, int64_t r_addend) {
        appendU64(rela, r_offset);
        appendU64(rela, (static_cast<uint64_t>(r_sym) << 32) | r_type);
        appendS64(rela, r_addend);
    };
    pushRela(0x08, 2, 275U, 0); // R_AARCH64_ADR_PREL_PG_HI21 -> ro_table_a
    pushRela(0x0c, 2, 277U, 0); // R_AARCH64_ADD_ABS_LO12_NC  -> ro_table_a
    pushRela(0x10, 3, 275U, 0); // R_AARCH64_ADR_PREL_PG_HI21 -> _totalram_pages
    pushRela(0x18, 4, 283U, 0); // R_AARCH64_CALL26           -> __kmalloc

    std::vector<uint8_t> elf(64, 0);
    auto align8 = [&]() { while (elf.size() % 8 != 0) elf.push_back(0); };

    const uint64_t text_off = elf.size();
    elf.insert(elf.end(), text.begin(), text.end());
    align8();
    const uint64_t ro_off = elf.size();
    elf.insert(elf.end(), rodata.begin(), rodata.end());
    align8();
    const uint64_t sym_off = elf.size();
    elf.insert(elf.end(), symtab.begin(), symtab.end());
    align8();
    const uint64_t str_off = elf.size();
    elf.insert(elf.end(), strtab_s.begin(), strtab_s.end());
    align8();
    const uint64_t rela_off = elf.size();
    elf.insert(elf.end(), rela.begin(), rela.end());
    align8();
    const uint64_t shstr_off = elf.size();
    elf.insert(elf.end(), shstrtab_s.begin(), shstrtab_s.end());
    align8();
    const uint64_t shoff = elf.size();

    auto pushShdr = [&](uint32_t name, uint32_t type, uint64_t flags, uint64_t offset,
                        uint64_t size, uint32_t link, uint32_t info, uint64_t entsize) {
        appendU32(elf, name);
        appendU32(elf, type);
        appendU64(elf, flags);
        appendU64(elf, 0);
        appendU64(elf, offset);
        appendU64(elf, size);
        appendU32(elf, link);
        appendU32(elf, info);
        appendU64(elf, 8);
        appendU64(elf, entsize);
    };
    pushShdr(0, 0, 0, 0, 0, 0, 0, 0);                                              // 0: SHT_NULL
    pushShdr(off_sh_text, 1, 6, text_off, text.size(), 0, 0, 0);                   // 1: .text
    pushShdr(off_sh_rodata, 1, 2, ro_off, rodata.size(), 0, 0, 0);                 // 2: .rodata
    pushShdr(off_sh_symtab, 2, 0, sym_off, symtab.size(), 4, 1, 24);               // 3: .symtab (link=4)
    pushShdr(off_sh_strtab, 3, 0, str_off, strtab_s.size(), 0, 0, 0);              // 4: .strtab
    pushShdr(off_sh_rela, 4, 0, rela_off, rela.size(), 3, 1, 24);                  // 5: .rela.text (link=3, info=1)
    pushShdr(off_sh_shstrtab, 3, 0, shstr_off, shstrtab_s.size(), 0, 0, 0);        // 6: .shstrtab

    // Populate ELF64 header
    elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 2; // ELFCLASS64
    elf[5] = 1; // ELFDATA2LSB
    elf[6] = 1; // EV_CURRENT
    uint16_t e_type = 1;       // ET_REL
    uint16_t e_machine = 183;  // EM_AARCH64
    uint32_t e_version = 1;
    uint16_t e_ehsize = 64;
    uint16_t e_shentsize = 64;
    uint16_t e_shnum = 7;
    uint16_t e_shstrndx = 6;
    std::memcpy(&elf[16], &e_type, 2);
    std::memcpy(&elf[18], &e_machine, 2);
    std::memcpy(&elf[20], &e_version, 4);
    std::memcpy(&elf[40], &shoff, 8);
    std::memcpy(&elf[52], &e_ehsize, 2);
    std::memcpy(&elf[58], &e_shentsize, 2);
    std::memcpy(&elf[60], &e_shnum, 2);
    std::memcpy(&elf[62], &e_shstrndx, 2);

    std::ofstream f(path, std::ios::binary);
    assert(f.good());
    f.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
    return path;
}

} // namespace

int main() {
    const std::string tmp_ko = "/tmp/test_ko_lifter_synth.ko";
    const std::string tmp_ll = "/tmp/test_ko_lifter_synth.ll";
    const std::string tmp_obj = "/tmp/test_ko_lifter_synth.o";
    writeRichSyntheticKo(tmp_ko);

    // Verify ELF64KoLoaderPass parsing, relocations, and .rodata slice size inference
    mali_bionic::ko_lifter::ParsedKoModule mod;
    std::string err;
    bool ok = mali_bionic::ko_lifter::parse_elf64_ko("r44p1", tmp_ko, mod, err);
    assert(ok && err.empty());
    assert(mod.profile_id == KO_PROFILE_R44P1);
    assert(mod.text.size() == 40U);
    assert(mod.rodata.size() == 16U);
    assert(mod.sym_by_name.count("kbase_check_flags") == 1U);
    assert(mod.relocAt(0x08) != nullptr && mod.relocAt(0x08)->r_type == 275U);
    assert(mod.relocAt(0x0c) != nullptr && mod.relocAt(0x0c)->r_type == 277U);
    assert(mod.relocAt(0x18) != nullptr && mod.relocAt(0x18)->sym_name == "__kmalloc");
    assert(mali_bionic::ko_lifter::infer_rodata_slice_size(mod, 0) == 8U);
    assert(mali_bionic::ko_lifter::infer_rodata_slice_size(mod, 8) == 8U);

    // Verify ForeignFunctionRegistry for both Bionic .so PLTs and Linux kernel .ko shims
    {
        auto ko_reg = mali_bionic::buildLinuxKernelForeignRegistry(mod, {"kbase_check_flags"});
        auto t_direct = ko_reg.lookupByName("kbase_check_flags");
        assert(t_direct.kind == mali_bionic::ForeignCallKind::DirectLiftedCallee);
        assert(t_direct.ir_symbol == "lifted_r44p1_kbase_check_flags");
        auto t_kmalloc = ko_reg.lookupByName("__kmalloc");
        assert(t_kmalloc.kind == mali_bionic::ForeignCallKind::KernelShimId);
        assert(t_kmalloc.shim_id == KO_SHIM_KMALLOC);
        auto t_copy = ko_reg.lookupByName("_copy_from_user_inatomic");
        assert(t_copy.kind == mali_bionic::ForeignCallKind::KernelShimId);
        assert(t_copy.shim_id == KO_SHIM_COPY_FROM_USER);
        auto t_unknown = ko_reg.lookupByName("some_unregistered_kernel_fn");
        assert(t_unknown.kind == mali_bionic::ForeignCallKind::KernelShimId);
        assert(t_unknown.shim_id == KO_SHIM_NOOP_EXTERNAL);

        std::map<uint64_t, std::string> plts = {{0x1000, "memcpy"}, {0x1010, "vkCreateDevice"}};
        std::map<std::string, size_t> plt_idx = {{"vkCreateDevice", 7}};
        auto so_reg = mali_bionic::ForeignFunctionRegistry::forBionicSo(plts, plt_idx);
        const auto *p_hot = so_reg.lookupByRva(0x1000);
        assert(p_hot && p_hot->kind == mali_bionic::ForeignCallKind::BionicHotInlinePlt);
        const auto *p_idx = so_reg.lookupByRva(0x1010);
        assert(p_idx && p_idx->kind == mali_bionic::ForeignCallKind::BionicIndexedPlt && p_idx->table_index == 7U);
    }

    // Verify unified single-.ko IR lifting + native x86-64 object codegen
    ok = mali_bionic::ko_lifter::lift_single_ko_module_to_ir(
        tmp_ko, "r44p1", tmp_ll, err, tmp_obj, false, true, true);
    if (!ok) {
        std::fprintf(stderr, "lift_single_ko_module_to_ir failed: %s\n", err.c_str());
        return 1;
    }

    std::ifstream lf(tmp_ll);
    std::string ir((std::istreambuf_iterator<char>(lf)), std::istreambuf_iterator<char>());

    // Function signature: i64 return, no `noalias` on %c, no `!alias.scope` metadata
    assert(ir.find("define dso_local i64 @lifted_r44p1_kbase_check_flags(ptr noundef nonnull align 16 %c)") != std::string::npos);
    assert(ir.find("!alias.scope") == std::string::npos);

    // Inline SSA NZCV flags from unified lifter (no legacy ko_flag_helpers.ll)
    assert(ir.find("@lifted_sub32_flags") == std::string::npos);
    assert(ir.find("%flag_z = alloca i1") != std::string::npos);

    // KoLifterPlugin hooks: tracing, .rodata relocation, global relocation, MRS SP_EL0, foreign shim, counters
    assert(ir.find("@lifted_ko_trace_fn_enter") != std::string::npos);
    assert(ir.find("@lifted_ko_trace_fn_exit") != std::string::npos);
    assert(ir.find("@lifted_ko_rodata_ptr_id") != std::string::npos);
    assert(ir.find("i64 " + std::to_string(LIFTED_KBASE_OFF_TOTALRAM_PAGES)) != std::string::npos);
    assert(ir.find("i64 " + std::to_string(LIFTED_KBASE_OFF_SP_EL0)) != std::string::npos);
    assert(ir.find("i64 " + std::to_string(LIFTED_KBASE_OFF_INSNS_EXECUTED)) != std::string::npos);
    assert(ir.find("i64 " + std::to_string(LIFTED_KBASE_OFF_CALLS_EXECUTED)) != std::string::npos);
    assert(ir.find("@lifted_kernel_shim_dispatch_id(ptr %c, i32 0, i32 " + std::to_string(KO_SHIM_KMALLOC) + ")") != std::string::npos);

    // ARMv8.1 LSE atomics decoded cleanly via AArch64MCDecoder (zero .word fallback)
    assert(ir.find("atomicrmw add ptr") != std::string::npos);
    assert(ir.find("cmpxchg ptr") != std::string::npos);

    // Verify canonical LiftedKbaseCPU ABI & static runtime library
    assert(lifted_kbase_cpu_abi_version() == LIFTED_KBASE_CPU_ABI_VERSION);
    assert(offsetof(LiftedKbaseCPU, cpu) == 0U);
    assert(offsetof(LiftedKbaseCPU, ko) == sizeof(AOTCPUState));
    LiftedKbaseCPU *kcpu = static_cast<LiftedKbaseCPU *>(std::calloc(1, sizeof(LiftedKbaseCPU)));
    assert(kcpu != nullptr);
    lifted_kbase_cpu_init(kcpu, nullptr, nullptr);
    assert(kcpu->cpu.sp != 0U);
    assert(kcpu->cpu.x[18] == reinterpret_cast<uintptr_t>(&kcpu->ko.scs_stack[0]));
    assert(kcpu->ko.sp_el0 == reinterpret_cast<uintptr_t>(&kcpu->ko.task_struct[0]));
    void *blk = lifted_ko_heap_alloc(kcpu, 64);
    assert(blk != nullptr);
    assert(lifted_ko_check_mem_access(kcpu, blk, 64, true));
    assert(lifted_ko_heap_free(kcpu, blk) == 0);
    std::free(kcpu);

    std::ifstream of(tmp_obj, std::ios::binary);
    assert(of.good());
    char magic[4] = {};
    of.read(magic, 4);
    assert(std::memcmp(magic, "\x7f""ELF", 4) == 0);

    std::remove(tmp_ko.c_str());
    std::remove(tmp_ll.c_str());
    std::remove(tmp_obj.c_str());

    std::printf("[PASS] test_ko_lifter\n");
    return 0;
}
