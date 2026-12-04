#include "crash_diagnostics.hpp"
#include "driver_image_locator.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void write_u16_le(std::vector<uint8_t>& buf, size_t off, uint16_t v) {
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFU);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
}

void write_u32_le(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFU);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

void write_u64_le(std::vector<uint8_t>& buf, size_t off, uint64_t v) {
    write_u32_le(buf, off, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    write_u32_le(buf, off + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

/// Builds a minimal valid ELF64 little-endian image containing an NT_GNU_BUILD_ID
/// note in either a PT_NOTE program header or an SHT_NOTE section header.
std::vector<uint8_t> make_synthetic_elf_with_build_id(const std::vector<uint8_t>& build_id,
                                                      bool use_phdr) {
    const size_t note_off = 0x100;
    const size_t note_len = 12 + 4 + ((build_id.size() + 3U) & ~size_t(3U));
    std::vector<uint8_t> elf(0x200, 0);

    elf[0] = 0x7f;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 2; // ELFCLASS64
    elf[5] = 1; // ELFDATA2LSB
    elf[6] = 1; // EV_CURRENT

    if (use_phdr) {
        const size_t phoff = 64;
        write_u64_le(elf, 0x20, phoff);
        write_u16_le(elf, 0x36, 56);
        write_u16_le(elf, 0x38, 1);
        write_u32_le(elf, phoff + 0, 4U); // PT_NOTE
        write_u64_le(elf, phoff + 8, note_off);
        write_u64_le(elf, phoff + 32, note_len);
    } else {
        const size_t shoff = 64;
        write_u64_le(elf, 0x28, shoff);
        write_u16_le(elf, 0x3a, 64);
        write_u16_le(elf, 0x3c, 1);
        write_u32_le(elf, shoff + 4, 7U); // SHT_NOTE
        write_u64_le(elf, shoff + 24, note_off);
        write_u64_le(elf, shoff + 32, note_len);
    }

    write_u32_le(elf, note_off + 0, 4U); // namesz ("GNU\0")
    write_u32_le(elf, note_off + 4, static_cast<uint32_t>(build_id.size()));
    write_u32_le(elf, note_off + 8, 3U); // NT_GNU_BUILD_ID
    std::memcpy(elf.data() + note_off + 12, "GNU\0", 4);
    std::memcpy(elf.data() + note_off + 16, build_id.data(), build_id.size());
    return elf;
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& data) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    assert(out.good());
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    assert(out.good());
}

void test_elf_build_id_parsing() {
    const std::vector<uint8_t> exynos_id = {
        0xd7, 0x40, 0xab, 0x26, 0x6e, 0x26, 0x60, 0x20,
        0xdb, 0x4d, 0x7c, 0xca, 0xf3, 0xbc, 0x84, 0x77
    };
    const std::vector<uint8_t> r54_id = {
        0x6e, 0xda, 0x07, 0x81, 0x4f, 0xe7, 0xdf, 0x7d,
        0x15, 0x0a, 0xfb, 0xc0, 0x06, 0xc0, 0x4e, 0x36,
        0xd2, 0x52, 0x8c, 0x21
    };

    const auto elf_phdr = make_synthetic_elf_with_build_id(exynos_id, true);
    std::string hex;
    assert(mali_bionic::oracle::parse_elf_gnu_build_id(elf_phdr.data(), elf_phdr.size(), hex));
    assert(hex == "d740ab266e266020db4d7ccaf3bc8477");
    assert(mali_bionic::oracle::build_id_matches(hex, "d740ab26"));
    assert(mali_bionic::oracle::build_id_matches(hex, "D740AB26"));
    assert(!mali_bionic::oracle::build_id_matches(hex, "6eda0781"));

    const auto elf_shdr = make_synthetic_elf_with_build_id(r54_id, false);
    assert(mali_bionic::oracle::parse_elf_gnu_build_id(elf_shdr.data(), elf_shdr.size(), hex));
    assert(hex == "6eda07814fe7df7d150afbc006c04e36d2528c21");
    assert(mali_bionic::oracle::build_id_matches(hex, "6eda0781"));
    assert(!mali_bionic::oracle::build_id_matches(hex, "d740ab26"));

    // Non-ELF buffer must fail cleanly.
    const std::vector<uint8_t> garbage(128, 0xAA);
    assert(!mali_bionic::oracle::parse_elf_gnu_build_id(garbage.data(), garbage.size(), hex));
}

void test_bundle_discovery_and_mismatch_rejection() {
    const fs::path tmp = fs::temp_directory_path() / "test_mali_driver_locator";
    fs::remove_all(tmp);

    const fs::path bundle_dir = tmp / "bundle";
    const fs::path cwd_dir    = tmp / "cwd";
    fs::create_directories(bundle_dir);
    fs::create_directories(cwd_dir / "ddk");

    const auto exynos_elf = make_synthetic_elf_with_build_id(
        {0xd7, 0x40, 0xab, 0x26, 0x6e, 0x26, 0x60, 0x20, 0xdb, 0x4d, 0x7c, 0xca, 0xf3, 0xbc, 0x84, 0x77},
        true);
    const auto r54_elf = make_synthetic_elf_with_build_id(
        {0x6e, 0xda, 0x07, 0x81, 0x4f, 0xe7, 0xdf, 0x7d, 0x15, 0x0a, 0xfb, 0xc0, 0x06, 0xc0, 0x4e, 0x36, 0xd2, 0x52, 0x8c, 0x21},
        true);

    const fs::path bundle_so = bundle_dir / "libGLES_mali-exynos9810-exynose-r38p1-bifrost.so";
    const fs::path wrong_cwd_so = cwd_dir / "ddk" / "libGLES_mali.so";
    write_bytes(bundle_so, exynos_elf);
    write_bytes(wrong_cwd_so, r54_elf);

    // Co-located bundle .so is found directly when self_dirs contains bundle_dir,
    // even if CWD contains a different DDK's ddk/libGLES_mali.so.
    const fs::path saved_cwd = fs::current_path();
    fs::current_path(cwd_dir);

    {
        const auto res = mali_bionic::oracle::resolve_driver_image(
            "exynos_r38p1_bifrost-starlte",
            "d740ab26",
            "ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so",
            nullptr,
            nullptr,
            {bundle_dir.string()},
            false);
        assert(res.ok);
        assert(res.selected_path == bundle_so.string());
        assert(res.selected_build_id == "d740ab266e266020db4d7ccaf3bc8477");
        assert(res.mismatched_candidates.empty());
    }

    // If the co-located bundle .so is missing and only wrong ddk/libGLES_mali.so exists in CWD,
    // auto-discovery must REJECT the mismatched .so and fail with a clear diagnostic.
    {
        const auto res = mali_bionic::oracle::resolve_driver_image(
            "exynos_r38p1_bifrost-starlte",
            "d740ab26",
            "ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so",
            nullptr,
            nullptr,
            {(tmp / "empty_dir").string()},
            false);
        assert(!res.ok);
        assert(!res.mismatched_candidates.empty());
        assert(res.error_message.find("d740ab26") != std::string::npos);
        assert(res.error_message.find("6eda0781") != std::string::npos);
    }

    // Explicit MALI_AOT_DRIVER_SO pointing at the wrong DDK must fail fast unless override is enabled.
    {
        const auto res = mali_bionic::oracle::resolve_driver_image(
            "exynos_r38p1_bifrost-starlte",
            "d740ab26",
            "ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so",
            nullptr,
            wrong_cwd_so.c_str(),
            {bundle_dir.string()},
            false);
        assert(!res.ok);
        assert(res.explicit_env_used);
        assert(res.error_message.find("Build-ID mismatch") != std::string::npos);
    }

    // Explicit override (allow_mismatch=true) permits loading even on Build-ID mismatch.
    {
        const auto res = mali_bionic::oracle::resolve_driver_image(
            "exynos_r38p1_bifrost-starlte",
            "d740ab26",
            "ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so",
            nullptr,
            wrong_cwd_so.c_str(),
            {bundle_dir.string()},
            true);
        assert(res.ok);
        assert(res.selected_path == wrong_cwd_so.string());
    }

    // Co-located libc++_shared.so next to the executable must come before CWD paths.
    {
        const auto lc = mali_bionic::oracle::build_libcpp_candidates(nullptr, {bundle_dir.string()});
        assert(!lc.empty());
        assert(lc[0] == (bundle_dir / "libc++_shared.so").string());
    }

    fs::current_path(saved_cwd);
    fs::remove_all(tmp);
}

void test_crash_diagnostics() {
    assert(mali_bionic::oracle::is_canonical_x64_addr(0x0000000400b37f54ULL));
    assert(mali_bionic::oracle::is_canonical_x64_addr(0x00007ffeaf68bec0ULL));
    assert(mali_bionic::oracle::is_canonical_x64_addr(0xffff800000000000ULL));
    assert(!mali_bionic::oracle::is_canonical_x64_addr(0xf86a7902f8410733ULL));

    // Exact register snapshot from the reported SIGBUS crash.
    mali_bionic::oracle::X64CrashRegs regs{};
    regs.values[5]  = 0x00005d666578d240ULL; // RDI
    regs.values[6]  = 0xf86a7902f8410733ULL; // RBP (non-canonical!)
    regs.values[7]  = 0x00007ffeaf68bec0ULL; // RSP
    regs.values[8]  = 0x0000000400b37f54ULL; // R8
    regs.values[12] = 0x0000000400b37f54ULL; // R12

    char buf[512];
    mali_bionic::oracle::format_fault_diagnosis(
        SIGBUS, SI_KERNEL, 0ULL, &regs,
        true, 0x400000000ULL, true, 0x500000000ULL,
        buf, sizeof(buf));
    std::string msg(buf);
    assert(msg.find("Non-canonical 64-bit address fault") != std::string::npos);
    assert(msg.find("RBP=0xf86a7902f8410733") != std::string::npos);
    assert(msg.find("Low-address fault") == std::string::npos);

    // True null dereference (SIGSEGV, SEGV_MAPERR, addr=0x8) still reports low-address fault.
    regs.values[6] = 0x00007ffeaf68bec0ULL;
    mali_bionic::oracle::format_fault_diagnosis(
        SIGSEGV, SEGV_MAPERR, 0x8ULL, &regs,
        true, 0x400000000ULL, true, 0x500000000ULL,
        buf, sizeof(buf));
    msg = buf;
    assert(msg.find("Low-address fault (0x8)") != std::string::npos);
}

} // namespace

int main() {
    test_elf_build_id_parsing();
    test_bundle_discovery_and_mismatch_rejection();
    test_crash_diagnostics();
    std::printf("[PASS] test_driver_image_locator\n");
    return 0;
}
