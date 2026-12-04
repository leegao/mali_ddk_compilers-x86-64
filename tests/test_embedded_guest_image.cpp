// Unit tests for embedded guest ELF64 packing (scripts/embed_guest_so.py),
// zlib decompression, Build-ID preservation under .text stripping, and
// memfd materialization for JIT mode.

#include "driver_image_locator.hpp"
#include "embedded_guest_image.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void write_u16(std::vector<uint8_t>& buf, size_t off, uint16_t v) {
    std::memcpy(&buf[off], &v, sizeof(v));
}

void write_u32(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    std::memcpy(&buf[off], &v, sizeof(v));
}

void write_u64(std::vector<uint8_t>& buf, size_t off, uint64_t v) {
    std::memcpy(&buf[off], &v, sizeof(v));
}

// Builds a minimal valid ELF64 with .shstrtab, .note.gnu.build-id, .text,
// .rodata, and .eh_frame so we can test strip-text vs keep-text end to end.
std::vector<uint8_t> make_synthetic_guest_elf(const std::vector<uint8_t>& build_id,
                                              uint32_t text_word,
                                              size_t text_bytes) {
    static const char kShStrRaw[] =
        "\0.shstrtab\0.note.gnu.build-id\0.text\0.rodata\0.eh_frame\0";
    const std::string shstrtab(kShStrRaw, sizeof(kShStrRaw) - 1);

    const size_t note_off = 0x100;
    const size_t note_sz = 16 + build_id.size();
    const size_t text_off = 0x200;
    const size_t rodata_off = text_off + text_bytes;
    const std::string rodata_payload = "r54p3-00eac0-synthetic-rodata-payload";
    const size_t rodata_sz = 0x100;
    const size_t eh_off = rodata_off + rodata_sz;
    const size_t eh_sz = 0x200;
    const size_t shstr_off = eh_off + eh_sz;
    const size_t sh_off = (shstr_off + shstrtab.size() + 15) & ~size_t(15);
    const size_t num_sh = 6;
    const size_t total_sz = sh_off + num_sh * 64;

    std::vector<uint8_t> elf(total_sz, 0);
    // ELF64 header
    elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 2; elf[5] = 1; elf[6] = 1;
    write_u16(elf, 0x10, 3);  // ET_DYN
    write_u16(elf, 0x12, 183); // EM_AARCH64
    write_u32(elf, 0x14, 1);
    write_u64(elf, 0x28, sh_off);
    write_u16(elf, 0x34, 64);
    write_u16(elf, 0x3a, 64);
    write_u16(elf, 0x3c, static_cast<uint16_t>(num_sh));
    write_u16(elf, 0x3e, 1); // .shstrtab index

    // .note.gnu.build-id
    write_u32(elf, note_off + 0, 4);
    write_u32(elf, note_off + 4, static_cast<uint32_t>(build_id.size()));
    write_u32(elf, note_off + 8, 3); // NT_GNU_BUILD_ID
    std::memcpy(&elf[note_off + 12], "GNU\0", 4);
    std::memcpy(&elf[note_off + 16], build_id.data(), build_id.size());

    // .text
    for (size_t off = 0; off + 4 <= text_bytes; off += 4) {
        write_u32(elf, text_off + off, text_word);
    }
    // .rodata
    std::memcpy(&elf[rodata_off], rodata_payload.data(), rodata_payload.size());
    // .eh_frame
    std::memset(&elf[eh_off], 0xAB, eh_sz);
    // .shstrtab
    std::memcpy(&elf[shstr_off], shstrtab.data(), shstrtab.size());

    auto write_sh = [&](size_t idx, uint32_t name_off, uint32_t type,
                        uint64_t addr, uint64_t off, uint64_t sz) {
        const size_t base = sh_off + idx * 64;
        write_u32(elf, base + 0, name_off);
        write_u32(elf, base + 4, type);
        write_u64(elf, base + 16, addr);
        write_u64(elf, base + 24, off);
        write_u64(elf, base + 32, sz);
    };
    const uint32_t n_shstr = 1;
    const uint32_t n_note = n_shstr + 10;
    const uint32_t n_text = n_note + 19;
    const uint32_t n_rodata = n_text + 6;
    const uint32_t n_eh = n_rodata + 8;

    write_sh(1, n_shstr, 3, 0, shstr_off, shstrtab.size());
    write_sh(2, n_note, 7, note_off, note_off, note_sz);
    write_sh(3, n_text, 1, 0x10000, text_off, text_bytes);
    write_sh(4, n_rodata, 1, 0x20000, rodata_off, rodata_sz);
    write_sh(5, n_eh, 1, 0x30000, eh_off, eh_sz);
    return elf;
}

void test_weak_defaults() {
    expect_true(!mali_bionic::oracle::has_embedded_driver_image(),
                "weak embedded driver image should be absent when not linked");
    expect_true(!mali_bionic::oracle::has_embedded_libcpp_image(),
                "weak embedded libcpp image should be absent when not linked");
}

void test_decompress_and_memfd() {
    const std::vector<uint8_t> bid = {0xde, 0xad, 0xbe, 0xef, 0x12, 0x34, 0x56, 0x78};
    // 0xD503201F = AArch64 NOP
    const auto elf = make_synthetic_guest_elf(bid, 0xD503201FU, 4096);

    uLongf comp_bound = compressBound(static_cast<uLong>(elf.size()));
    std::vector<uint8_t> comp(comp_bound);
    int zrc = compress2(comp.data(), &comp_bound, elf.data(),
                        static_cast<uLong>(elf.size()), 6);
    expect_true(zrc == Z_OK, "zlib compress2 should succeed");
    comp.resize(comp_bound);

    mali_bionic::oracle::EmbeddedImageView view;
    view.compressed_data = comp.data();
    view.compressed_size = comp.size();
    view.uncompressed_size = elf.size();
    view.text_stripped = false;

    std::vector<uint8_t> out;
    std::string err;
    expect_true(mali_bionic::oracle::decompress_embedded_image(view, out, &err),
                "decompress_embedded_image should succeed on valid payload");
    expect_true(out == elf, "decompressed ELF should match input byte-for-byte");

    std::string parsed_bid;
    expect_true(mali_bionic::oracle::parse_elf_gnu_build_id(out.data(), out.size(), parsed_bid),
                "parse_elf_gnu_build_id should parse decompressed ELF");
    expect_true(parsed_bid == "deadbeef12345678", "parsed Build-ID should match");

    // Corrupt payload must fail cleanly.
    std::vector<uint8_t> bad_comp = comp;
    bad_comp[bad_comp.size() / 2] ^= 0xFF;
    mali_bionic::oracle::EmbeddedImageView bad_view = view;
    bad_view.compressed_data = bad_comp.data();
    std::vector<uint8_t> bad_out;
    expect_true(!mali_bionic::oracle::decompress_embedded_image(bad_view, bad_out, &err),
                "decompress_embedded_image should reject corrupt zlib stream");

    // Wrong uncompressed_size must fail cleanly.
    mali_bionic::oracle::EmbeddedImageView wrong_sz = view;
    wrong_sz.uncompressed_size = elf.size() + 16;
    expect_true(!mali_bionic::oracle::decompress_embedded_image(wrong_sz, bad_out, &err),
                "decompress_embedded_image should reject uncompressed_size mismatch");

    // Memfd materialization round-trip.
    std::string proc_path;
    int fd = mali_bionic::oracle::materialize_elf_to_memfd(out, "test_mali_guest.so", proc_path, &err);
    expect_true(fd >= 0, "materialize_elf_to_memfd should return a valid fd");
    expect_true(proc_path.rfind("/proc/self/fd/", 0) == 0,
                "materialize_elf_to_memfd should return /proc/self/fd/<N>");
    if (fd >= 0) {
        std::ifstream in(proc_path, std::ios::binary);
        std::vector<uint8_t> readback((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
        expect_true(readback == elf, "memfd /proc/self/fd/<N> readback should match ELF");
        close(fd);
    }
}

void test_packer_script_strip_vs_keep() {
#ifdef MALI_EMBED_SCRIPT_PATH
    const std::string script = MALI_EMBED_SCRIPT_PATH;
    const std::string tmp_dir = "/tmp/test_embed_guest_" + std::to_string(getpid());
    std::string mk = "mkdir -p " + tmp_dir;
    expect_true(std::system(mk.c_str()) == 0, "mkdir temp dir for packer test");

    const std::vector<uint8_t> bid = {0x6e, 0xda, 0x07, 0x81, 0x4f, 0xe7, 0xdf, 0x7d};
    const auto elf = make_synthetic_guest_elf(bid, 0xD503201FU, 16384);
    const std::string in_so = tmp_dir + "/guest.so";
    {
        std::ofstream f(in_so, std::ios::binary);
        f.write(reinterpret_cast<const char*>(elf.data()), static_cast<std::streamsize>(elf.size()));
    }

    const std::string strip_bin = tmp_dir + "/strip.zlib";
    const std::string strip_asm = tmp_dir + "/strip.S";
    const std::string keep_bin = tmp_dir + "/keep.zlib";
    const std::string keep_asm = tmp_dir + "/keep.S";

    std::string cmd_strip = "python3 " + script + " --input " + in_so +
                            " --symbol-prefix mali_embedded_driver_so --out-bin " + strip_bin +
                            " --out-asm " + strip_asm + " --strip-text >/dev/null";
    std::string cmd_keep = "python3 " + script + " --input " + in_so +
                           " --symbol-prefix mali_embedded_driver_so --out-bin " + keep_bin +
                           " --out-asm " + keep_asm + " --keep-text >/dev/null";
    expect_true(std::system(cmd_strip.c_str()) == 0, "embed_guest_so.py --strip-text should succeed");
    expect_true(std::system(cmd_keep.c_str()) == 0, "embed_guest_so.py --keep-text should succeed");

    auto load_file = [](const std::string& p) {
        std::ifstream f(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
    };
    const auto strip_comp = load_file(strip_bin);
    const auto keep_comp = load_file(keep_bin);
    expect_true(!strip_comp.empty() && !keep_comp.empty(), "compressed outputs should be non-empty");

    // Decompress stripped payload and verify .text/.eh_frame are zeroed while
    // .rodata and .note.gnu.build-id are intact.
    mali_bionic::oracle::EmbeddedImageView sv{strip_comp.data(), strip_comp.size(), elf.size(), true};
    std::vector<uint8_t> strip_elf;
    std::string err;
    expect_true(mali_bionic::oracle::decompress_embedded_image(sv, strip_elf, &err),
                "decompression of --strip-text payload should succeed");
    bool text_all_zero = true;
    for (size_t i = 0x200; i < 0x200 + 16384; ++i) {
        if (strip_elf[i] != 0) { text_all_zero = false; break; }
    }
    expect_true(text_all_zero, "--strip-text must zero all bytes of .text");
    bool eh_all_zero = true;
    const size_t eh_off = 0x200 + 16384 + 0x100;
    for (size_t i = eh_off; i < eh_off + 0x200; ++i) {
        if (strip_elf[i] != 0) { eh_all_zero = false; break; }
    }
    expect_true(eh_all_zero, "--strip-text must zero all bytes of .eh_frame");
    const std::string ro_expect = "r54p3-00eac0-synthetic-rodata-payload";
    expect_true(std::memcmp(&strip_elf[0x200 + 16384], ro_expect.data(), ro_expect.size()) == 0,
                "--strip-text must preserve .rodata byte-for-byte");
    std::string strip_bid;
    expect_true(mali_bionic::oracle::parse_elf_gnu_build_id(strip_elf.data(), strip_elf.size(), strip_bid),
                "--strip-text must preserve .note.gnu.build-id");
    expect_true(strip_bid == "6eda07814fe7df7d", "stripped ELF Build-ID should match");

    // Decompress keep-text payload and verify full .text preservation.
    mali_bionic::oracle::EmbeddedImageView kv{keep_comp.data(), keep_comp.size(), elf.size(), false};
    std::vector<uint8_t> keep_elf;
    expect_true(mali_bionic::oracle::decompress_embedded_image(kv, keep_elf, &err),
                "decompression of --keep-text payload should succeed");
    expect_true(keep_elf == elf, "--keep-text payload must preserve full ELF including .text");

    // Verify LDR literal safety guard refuses to strip .text containing an in-.text LDR literal.
    // 0x58000020 = LDR X0, .+4 (imm19=1, target = pc+4 inside .text)
    const auto lit_elf = make_synthetic_guest_elf(bid, 0x58000020U, 256);
    const std::string lit_so = tmp_dir + "/lit.so";
    {
        std::ofstream f(lit_so, std::ios::binary);
        f.write(reinterpret_cast<const char*>(lit_elf.data()), static_cast<std::streamsize>(lit_elf.size()));
    }
    std::string cmd_lit = "python3 " + script + " --input " + lit_so +
                          " --symbol-prefix mali_embedded_driver_so --out-bin " + tmp_dir + "/lit.zlib" +
                          " --out-asm " + tmp_dir + "/lit.S --strip-text >/dev/null 2>&1";
    expect_true(std::system(cmd_lit.c_str()) != 0,
                "--strip-text must refuse to strip .text when in-.text LDR literal pool exists");

    std::string rm = "rm -rf " + tmp_dir;
    (void)std::system(rm.c_str());
#endif
}

} // namespace

int main() {
    test_weak_defaults();
    test_decompress_and_memfd();
    test_packer_script_strip_vs_keep();
    if (g_failures == 0) {
        std::printf("test_embedded_guest_image: ALL PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_embedded_guest_image: %d FAILED\n", g_failures);
    return 1;
}
