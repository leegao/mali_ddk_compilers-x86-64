#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "lifting/ko_lifter.hpp"
#include "lifted_kbase_cpu.h"

namespace {

void appendU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
}

void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
}

void appendU64(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
}

// Synthesizes a minimal valid AArch64 ELF64 ET_REL (.ko) containing a single
// `kbase_check_flags` function (`cmp w0, #1; cset w0, eq; ret`) and a small
// `.rodata` section so the unit test runs without external kernel binaries.
std::string writeMinimalSyntheticKo(const std::string& path) {
    // .text: 3 AArch64 instructions (12 bytes)
    //   0x0: cmp w0, #1      -> 0x7100041f
    //   0x4: cset w0, eq     -> 0x1a9f17e0
    //   0x8: ret             -> 0xd65f03c0
    std::vector<uint8_t> text;
    appendU32(text, 0x7100041fU);
    appendU32(text, 0x1a9f17e0U);
    appendU32(text, 0xd65f03c0U);

    // .rodata: 16 bytes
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
    const uint32_t off_sh_shstrtab = static_cast<uint32_t>(shstrtab_s.size());
    shstrtab_s += ".shstrtab"; shstrtab_s.push_back('\0');

    // .strtab
    std::string strtab_s;
    strtab_s.push_back('\0');
    const uint32_t off_sym_fn = static_cast<uint32_t>(strtab_s.size());
    strtab_s += "kbase_check_flags"; strtab_s.push_back('\0');
    const uint32_t off_sym_ro = static_cast<uint32_t>(strtab_s.size());
    strtab_s += "ro_table_a"; strtab_s.push_back('\0');

    // .symtab (3 Elf64_Sym entries x 24 bytes)
    std::vector<uint8_t> symtab;
    auto pushSym = [&](uint32_t name, uint8_t info, uint16_t shndx, uint64_t val, uint64_t sz) {
        appendU32(symtab, name);
        symtab.push_back(info);
        symtab.push_back(0); // st_other
        appendU16(symtab, shndx);
        appendU64(symtab, val);
        appendU64(symtab, sz);
    };
    pushSym(0, 0, 0, 0, 0);                              // STN_UNDEF
    pushSym(off_sym_fn, (1U << 4) | 2U, 1, 0, 12);       // STB_GLOBAL | STT_FUNC in .text (shndx 1)
    pushSym(off_sym_ro, (1U << 4) | 1U, 2, 0, 8);        // STB_GLOBAL | STT_OBJECT in .rodata (shndx 2)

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
    const uint64_t shstr_off = elf.size();
    elf.insert(elf.end(), shstrtab_s.begin(), shstrtab_s.end());
    align8();
    const uint64_t shoff = elf.size();

    auto pushShdr = [&](uint32_t name, uint32_t type, uint64_t flags, uint64_t offset,
                        uint64_t size, uint32_t link, uint32_t info, uint64_t entsize) {
        appendU32(elf, name);
        appendU32(elf, type);
        appendU64(elf, flags);
        appendU64(elf, 0); // sh_addr
        appendU64(elf, offset);
        appendU64(elf, size);
        appendU32(elf, link);
        appendU32(elf, info);
        appendU64(elf, 8); // sh_addralign
        appendU64(elf, entsize);
    };
    pushShdr(0, 0, 0, 0, 0, 0, 0, 0);                                              // 0: SHT_NULL
    pushShdr(off_sh_text, 1, 6, text_off, text.size(), 0, 0, 0);                   // 1: .text
    pushShdr(off_sh_rodata, 1, 2, ro_off, rodata.size(), 0, 0, 0);                 // 2: .rodata
    pushShdr(off_sh_symtab, 2, 0, sym_off, symtab.size(), 4, 1, 24);               // 3: .symtab (link=4)
    pushShdr(off_sh_strtab, 3, 0, str_off, strtab_s.size(), 0, 0, 0);              // 4: .strtab
    pushShdr(off_sh_shstrtab, 3, 0, shstr_off, shstrtab_s.size(), 0, 0, 0);        // 5: .shstrtab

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
    uint16_t e_shnum = 6;
    uint16_t e_shstrndx = 5;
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
    f.write(reinterpret_cast<const char*>(elf.data()), static_cast<std::streamsize>(elf.size()));
    return path;
}

} // namespace

int main() {
    const std::string tmp_ko = "/tmp/test_ko_lifter_synth.ko";
    const std::string tmp_ll = "/tmp/test_ko_lifter_synth.ll";
    const std::string tmp_obj = "/tmp/test_ko_lifter_synth.o";
    writeMinimalSyntheticKo(tmp_ko);

    // 1. Verify ELF64 ET_REL parsing and .rodata slice size inference
    ultrs::ko_lifter::ParsedKoModule mod;
    std::string err;
    bool ok = ultrs::ko_lifter::parse_elf64_ko("r44p1", tmp_ko, mod, err);
    assert(ok && err.empty());
    assert(mod.profile_id == 0U);
    assert(mod.text.size() == 12U);
    assert(mod.rodata.size() == 16U);
    assert(mod.sym_by_name.count("kbase_check_flags") == 1U);
    assert(ultrs::ko_lifter::infer_rodata_slice_size(mod, 0) == 8U);
    assert(ultrs::ko_lifter::infer_rodata_slice_size(mod, 8) == 8U);

    // 2. Verify single-.ko IR lifting + native x86-64 object codegen
    ok = ultrs::ko_lifter::lift_single_ko_module_to_ir(
        tmp_ko, "r44p1", tmp_ll, err, tmp_obj, false, true, true);
    if (!ok) {
        std::fprintf(stderr, "lift_single_ko_module_to_ir failed: %s\n", err.c_str());
        return 1;
    }

    std::ifstream lf(tmp_ll);
    std::string ir((std::istreambuf_iterator<char>(lf)), std::istreambuf_iterator<char>());
    assert(ir.find("define dso_local i64 @lifted_r44p1_kbase_check_flags(") != std::string::npos);
    assert(ir.find("@lifted_ko_trace_fn_enter") != std::string::npos);
    assert(ir.find("@lifted_ko_trace_fn_exit") != std::string::npos);
    assert(ir.find("@lifted_sub32_flags") != std::string::npos);
    assert(ir.find("i64 785") != std::string::npos);
    assert(ir.find("i64 872") != std::string::npos);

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
