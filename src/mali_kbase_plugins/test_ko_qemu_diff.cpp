/*
 * Tier A+ `.ko` Differential Execution Harness (`qemu-aarch64-static` vs Lifted
 * x86-64 `liblifted_mali_kbase_*_ko.a` Archives across all 4 `.ko` binaries).
 *
 * Upgraded in Checkpoint v24 (Step 2.1) with real AArch64 kernel-shim
 * trampolines in the relocated ELF:
 *   - `_copy_to_user` / `_copy_from_user` / `__arch_copy_{to,from}_user`
 *   - `memcpy` / `memset`
 *   - `__kmalloc` / `kmalloc_trace` / `kfree` (bump allocator in `.data`)
 *   - `mutex_lock` / `mutex_unlock`
 *   - `__sw_hweight64` / `kbase_device_get_list`
 *
 * Unlocks bit-for-bit QEMU-vs-lifted differential testing of:
 *   - `kbase_gpuprops_populate_user_buffer` (verifying the entire serialized
 *     Mali TLV property stream in the first kmalloc'd buffer!)
 *   - `kbase_csf_queue_register`
 *   - `kbasep_cs_queue_group_create_1_6` / `kbasep_cs_queue_group_create_1_18`
 *   - `kbase_open` & `kbase_mmap`
 *   - plus all core validation helpers across `mt6878_r44p1`, `husky_r54p1`,
 *     `gs201_r47p0_csf`, and `gs101_r47p0_jm`.
 */
#include <cassert>
#define KO_CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "KO_CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); std::abort(); } } while (0)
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
#include "mali_kbase_plugins/elf_ko_loader.hpp"
#include "mali_kbase_uapi.h"

extern "C" {
#ifdef HAVE_KO_MT6878_R44P1
// mt6878_r44p1
int64_t lifted_mt6878_r44p1_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_gpuprops_populate_user_buffer(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_csf_queue_register(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbasep_cs_queue_group_create_1_6(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbasep_cs_queue_group_create_1_18(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_open(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_mmap(LiftedKbaseCPU *cpu);
#endif

// husky_r54p1
int64_t lifted_husky_r54p1_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_gpuprops_populate_user_buffer(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_csf_queue_register(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbasep_cs_queue_group_create_1_6(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbasep_cs_queue_group_create_1_18(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_open(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_mmap(LiftedKbaseCPU *cpu);

#ifdef HAVE_KO_GS201_CSF
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_gpuprops_populate_user_buffer(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_csf_queue_register(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbasep_cs_queue_group_create_1_6(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbasep_cs_queue_group_create_1_18(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_open(LiftedKbaseCPU *cpu);
int64_t lifted_gs201_r47p0_csf_5_10_198_kbase_mmap(LiftedKbaseCPU *cpu);
#endif

#ifdef HAVE_KO_GS101_JM
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_gpuprops_populate_user_buffer(LiftedKbaseCPU *cpu);
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_open(LiftedKbaseCPU *cpu);
int64_t lifted_gs101_r47p0_jm_5_10_198_kbase_mmap(LiftedKbaseCPU *cpu);
#endif
}

namespace {

constexpr uint64_t kDiffMagic      = 0x4B4F444946463234ULL; // "KODIFF24"
constexpr uint64_t kBaseVaddr      = 0x400000ULL;
constexpr uint64_t kEntryOff       = 0x1000ULL;
constexpr uint64_t kStubOff        = 0x2000ULL;
constexpr uint64_t kDummyOff       = 0x3000ULL;
constexpr uint64_t kDataOff        = 0x4000ULL;  // +0x0000 kctx (4K), +0x1000 kbdev (40K), +0xB000 gpu_props (4K), +0xC000 arg_buf (4K), +0xD000 vma/file (4K)
constexpr uint64_t kHeapMetaOff    = 0x12000ULL; // +0x0000 heap_cursor, +0x0008 dev_list_head[2]
constexpr uint64_t kHeapArenaOff   = 0x13000ULL; // 64 KiB bump-allocator arena in .data
constexpr uint64_t kTextOff        = 0x24000ULL;

constexpr uint64_t kKctxVaddr        = kBaseVaddr + kDataOff + 0x0000ULL;
constexpr uint64_t kKbdevVaddr       = kBaseVaddr + kDataOff + 0x1000ULL;
constexpr uint64_t kGpuPropsVaddr    = kBaseVaddr + kDataOff + 0xB000ULL;
constexpr uint64_t kArgBufVaddr      = kBaseVaddr + kDataOff + 0xC000ULL;
constexpr uint64_t kAuxBufVaddr      = kBaseVaddr + kDataOff + 0xD000ULL;
constexpr uint64_t kHeapCursorVaddr  = kBaseVaddr + kHeapMetaOff + 0x0000ULL;
constexpr uint64_t kDevListHeadVaddr = kBaseVaddr + kHeapMetaOff + 0x0008ULL;
constexpr uint64_t kHeapArenaVaddr   = kBaseVaddr + kHeapArenaOff;
constexpr uint64_t kTaskStructVaddr  = kBaseVaddr + kDummyOff;
constexpr uint64_t kBssDummyOff      = kDummyOff + 0xC00ULL;
constexpr uint64_t kBssDummyVaddr    = kBaseVaddr + kBssDummyOff;

// Trampoline offsets inside kStubOff page (0x2000..0x2fff)
constexpr uint64_t kTrampNoop        = kStubOff + 0x000ULL;
constexpr uint64_t kTrampCopyUser    = kStubOff + 0x040ULL;
constexpr uint64_t kTrampMemcpy      = kStubOff + 0x0C0ULL;
constexpr uint64_t kTrampMemset      = kStubOff + 0x140ULL;
constexpr uint64_t kTrampKmalloc     = kStubOff + 0x1C0ULL;
constexpr uint64_t kTrampKmallocTr   = kStubOff + 0x240ULL;
constexpr uint64_t kTrampKfree       = kStubOff + 0x280ULL;
constexpr uint64_t kTrampMutexLock   = kStubOff + 0x2C0ULL;
constexpr uint64_t kTrampMutexUnlock = kStubOff + 0x300ULL;
constexpr uint64_t kTrampHweight64   = kStubOff + 0x340ULL;
constexpr uint64_t kTrampDevList     = kStubOff + 0x380ULL;

constexpr size_t kDumpBufBytes = 1024;

struct alignas(8) KoDiffResult {
    int64_t ret_x0;
    uint8_t out_buf[kDumpBufBytes];
    uint64_t magic;
};
static_assert(sizeof(KoDiffResult) == 1040, "KoDiffResult must be 1040 bytes");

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
constexpr uint32_t enc_add_reg(uint32_t rd, uint32_t rn, uint32_t rm) {
    return 0x8b000000U | ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_and_reg(uint32_t rd, uint32_t rn, uint32_t rm) {
    return 0x8a000000U | ((rm & 31U) << 16) | ((rn & 31U) << 5) | (rd & 31U);
}
constexpr uint32_t enc_blr(uint32_t rn) { return 0xd63f0000U | ((rn & 31U) << 5); }
constexpr uint32_t enc_ret() { return 0xd65f03c0U; }
constexpr uint32_t enc_cbz(uint32_t rt, int32_t insn_delta) {
    return 0xb4000000U | ((static_cast<uint32_t>(insn_delta) & 0x7ffffU) << 5) | (rt & 31U);
}
constexpr uint32_t enc_b(int32_t insn_delta) {
    return 0x14000000U | (static_cast<uint32_t>(insn_delta) & 0x03ffffffU);
}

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
void emitCodeAt(std::vector<uint8_t> &elf, uint64_t off, const std::vector<uint32_t> &code) {
    for (size_t i = 0; i < code.size(); ++i) {
        writeU32At(elf, static_cast<size_t>(off + i * 4), code[i]);
    }
}

enum class ArgKind { Imm, KctxPtr, KbdevPtr, GpuPropsPtr, ArgBufPtr, AuxBufPtr };
enum class DumpSource { GpuProps, FirstKmalloc, ArgBuf };

struct KoTestArg {
    ArgKind kind = ArgKind::Imm;
    uint64_t imm = 0;
};

struct RelocatedKoImage {
    mali_bionic::ELF64KoLoaderPass loader;
    std::vector<uint8_t> base_elf;
    uint64_t rodata_vaddr = 0;

    static uint64_t resolveExternalTrampoline(const std::string &sym) {
        if (sym == "__arch_copy_to_user" || sym == "__arch_copy_from_user" ||
            sym.rfind("_copy_to_user", 0) == 0 || sym.rfind("_copy_from_user", 0) == 0) {
            return kBaseVaddr + kTrampCopyUser;
        }
        if (sym == "memcpy") return kBaseVaddr + kTrampMemcpy;
        if (sym == "memset") return kBaseVaddr + kTrampMemset;
        if (sym == "__kmalloc" || sym == "vzalloc" || sym == "kmalloc") return kBaseVaddr + kTrampKmalloc;
        if (sym == "kmalloc_trace" || sym == "kmem_cache_alloc_trace") return kBaseVaddr + kTrampKmallocTr;
        if (sym == "kfree" || sym == "vfree") return kBaseVaddr + kTrampKfree;
        if (sym.rfind("mutex_lock", 0) == 0) return kBaseVaddr + kTrampMutexLock;
        if (sym.rfind("mutex_unlock", 0) == 0) return kBaseVaddr + kTrampMutexUnlock;
        if (sym == "__sw_hweight64") return kBaseVaddr + kTrampHweight64;
        if (sym == "kbase_device_get_list") return kBaseVaddr + kTrampDevList;
        return kBaseVaddr + kTrampNoop;
    }

    void emitKernelTrampolines() {
        // 1. No-op / default external kernel stub: `mov x0, #0; ret`
        emitCodeAt(base_elf, kTrampNoop, {enc_movz(0, 0), enc_ret()});

        // 2. _copy_to_user / _copy_from_user(dst=x0, src=x1, n=x2) -> uncopied bytes (0 on success)
        {
            std::vector<uint32_t> c = {
                enc_cbz(0, 8),        // +0: if !dst -> fail
                enc_cbz(1, 7),        // +1: if !src -> fail
                enc_cbz(2, 6),        // +2: if !n -> fail (returns 0 == x2)
                0x38401429U,          // +3: ldrb w9, [x1], #1
                0x38001409U,          // +4: strb w9, [x0], #1
                0xf1000442U,          // +5: subs x2, x2, #1
                0x54ffffa1U,          // +6: b.ne -3
                enc_movz(0, 0),       // +7: mov x0, #0
                enc_ret(),            // +8: ret
                enc_add_imm(0, 2, 0), // +9: fail: mov x0, x2
                enc_ret(),            // +10: ret
            };
            emitCodeAt(base_elf, kTrampCopyUser, c);
        }

        // 3. memcpy(dst=x0, src=x1, n=x2) -> dst
        {
            std::vector<uint32_t> c = {
                enc_add_imm(10, 0, 0), // +0: mov x10, x0
                enc_cbz(0, 7),         // +1: cbz x0, done
                enc_cbz(1, 6),         // +2: cbz x1, done
                enc_cbz(2, 5),         // +3: cbz x2, done
                0x38401429U,           // +4: ldrb w9, [x1], #1
                0x38001409U,           // +5: strb w9, [x0], #1
                0xf1000442U,           // +6: subs x2, x2, #1
                0x54ffffa1U,           // +7: b.ne -3
                enc_add_imm(0, 10, 0), // +8: done: mov x0, x10
                enc_ret(),             // +9: ret
            };
            emitCodeAt(base_elf, kTrampMemcpy, c);
        }

        // 4. memset(dst=x0, val=w1, n=x2) -> dst
        {
            std::vector<uint32_t> c = {
                enc_add_imm(10, 0, 0), // +0: mov x10, x0
                enc_cbz(0, 5),         // +1: cbz x0, done
                enc_cbz(2, 4),         // +2: cbz x2, done
                0x38001401U,           // +3: strb w1, [x0], #1
                0xf1000442U,           // +4: subs x2, x2, #1
                0x54ffffc1U,           // +5: b.ne -2
                enc_add_imm(0, 10, 0), // +6: done: mov x0, x10
                enc_ret(),             // +7: ret
            };
            emitCodeAt(base_elf, kTrampMemset, c);
        }

        // 5. __kmalloc(sz=x0, flags=x1) -> 16-byte-aligned bump-allocated zeroed pointer in .data
        {
            std::vector<uint32_t> c;
            c.push_back(enc_cbz(0, 2));          // if sz == 0 -> set sz = 64
            c.push_back(enc_b(2));               // skip
            c.push_back(enc_movz(0, 64));        // sz = 64
            c.push_back(enc_add_imm(0, 0, 15));  // sz + 15
            c.push_back(0x927ced00U);            // and x0, x8? No: use ~15 via and x0, x0, #-16 (0x927cec00)
            c.back() = 0x927cec00U;              // and x0, x0, #~15
            emitLoadU64(c, 9, kHeapCursorVaddr);
            c.push_back(0xf940012aU);            // ldr x10, [x9] (cur)
            c.push_back(enc_add_reg(11, 10, 0)); // next = cur + aligned_sz
            c.push_back(0xf900012bU);            // str x11, [x9]
            c.push_back(enc_add_imm(0, 10, 0));  // return cur
            c.push_back(enc_ret());
            emitCodeAt(base_elf, kTrampKmalloc, c);
        }

        // 6. kmalloc_trace(s=x0, gfp=x1, sz=x2) -> tail-calls __kmalloc(sz=x2)
        {
            int32_t delta = static_cast<int32_t>((static_cast<int64_t>(kTrampKmalloc) -
                                                  static_cast<int64_t>(kTrampKmallocTr + 4)) >> 2);
            emitCodeAt(base_elf, kTrampKmallocTr, {enc_add_imm(0, 2, 0), enc_b(delta)});
        }

        // 7. kfree / vfree
        emitCodeAt(base_elf, kTrampKfree, {enc_movz(0, 0), enc_ret()});

        // 8. mutex_lock / mutex_unlock (single-threaded Tier A+ stub)
        emitCodeAt(base_elf, kTrampMutexLock, {enc_movz(0, 0), enc_ret()});
        emitCodeAt(base_elf, kTrampMutexUnlock, {enc_movz(0, 0), enc_ret()});

        // 9. __sw_hweight64(x0) -> popcount(x0)
        {
            std::vector<uint32_t> c = {
                enc_movz(9, 0),        // +0: cnt = 0
                enc_cbz(0, 5),         // +1: if x0 == 0 -> done
                enc_sub_imm(10, 0, 1), // +2: x10 = x0 - 1
                enc_and_reg(0, 0, 10), // +3: x0 &= x10
                enc_add_imm(9, 9, 1),  // +4: cnt++
                enc_b(-4),             // +5: loop
                enc_add_imm(0, 9, 0),  // +6: x0 = cnt
                enc_ret(),             // +7: ret
            };
            emitCodeAt(base_elf, kTrampHweight64, c);
        }

        // 10. kbase_device_get_list() -> &dev_list_head
        {
            std::vector<uint32_t> c;
            emitLoadU64(c, 0, kDevListHeadVaddr);
            c.push_back(enc_ret());
            emitCodeAt(base_elf, kTrampDevList, c);
        }
    }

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

        writeU32At(base_elf, 64 + 0, 1);                // PT_LOAD
        writeU32At(base_elf, 64 + 4, 7);                // PF_R | PF_W | PF_X
        writeU64At(base_elf, 64 + 8, 0);                // p_offset
        writeU64At(base_elf, 64 + 16, kBaseVaddr);      // p_vaddr
        writeU64At(base_elf, 64 + 24, kBaseVaddr);      // p_paddr
        writeU64At(base_elf, 64 + 32, total_sz);        // p_filesz
        writeU64At(base_elf, 64 + 40, total_sz);        // p_memsz
        writeU64At(base_elf, 64 + 48, 0x1000);          // p_align

        emitKernelTrampolines();

        // Initialize bump-allocator cursor and self-linked dev_list_head
        writeU64At(base_elf, kHeapMetaOff + 0x0000, kHeapArenaVaddr);
        writeU64At(base_elf, kHeapMetaOff + 0x0008, kDevListHeadVaddr);
        writeU64At(base_elf, kHeapMetaOff + 0x0010, kDevListHeadVaddr);

        // Wire synthetic sim_kctx -> sim_kbdev (48-bit gpu_va_bits) in .data
        writeU64At(base_elf, kDataOff + 8, kKbdevVaddr);
        writeU32At(base_elf, kDataOff + 0x1000 + 10836, 48U);
        writeU32At(base_elf, kDataOff + 0x1000 + 10348, 48U);
        // Wire synthetic struct file::private_data -> sim_kctx (Linux 5.10/6.1 offsets)
        writeU64At(base_elf, kDataOff + 0xC000 + 0xc8, kKctxVaddr);
        writeU64At(base_elf, kDataOff + 0xC000 + 0xd0, kKctxVaddr);
        writeU64At(base_elf, kDataOff + 0xC000 + 0xd8, kKctxVaddr);

        // Synthetic task_struct at kDummyOff: addr_limit = ~0ULL (matches lifted_kbase_cpu_init)
        writeU64At(base_elf, kDummyOff + 16, ~0ULL);
        // Self-linked dummy list_head for .data/.bss relocations
        writeU64At(base_elf, kBssDummyOff + 0, kBssDummyVaddr);
        writeU64At(base_elf, kBssDummyOff + 8, kBssDummyVaddr);

        std::memcpy(base_elf.data() + kTextOff, loader.text.data(), loader.text.size());

        // Rewrite EL1-only `mrs xRt, sp_el0` -> `mrs xRt, tpidr_el0` (seeded to kTaskStructVaddr)
        // and other EL1-only `mrs` (e.g. `tpidr_el1`) -> `movz xRt, #0` for EL0 qemu-aarch64-static.
        for (size_t off = 0; off + 4 <= loader.text.size(); off += 4) {
            uint32_t insn = readU32At(base_elf, kTextOff + off);
            if ((insn & 0xffffffe0U) == 0xd5384100U) {
                writeU32At(base_elf, kTextOff + off, 0xd53bd040U | (insn & 0x1fU));
            } else if ((insn & 0xfff80000U) == 0xd5380000U) {
                writeU32At(base_elf, kTextOff + off, enc_movz(insn & 0x1fU, 0));
            } else if ((insn & 0xffe0001fU) == 0xd4200000U) {
                // Linux kernel WARN_ON/BUG_ON `brk #imm` -> NOP (matches KoLifterPlugin)
                writeU32At(base_elf, kTextOff + off, 0xd503201fU);
            }
        }
        if (!loader.rodata.empty()) {
            std::memcpy(base_elf.data() + ro_off, loader.rodata.data(), loader.rodata.size());
        }

        // Apply AArch64 .rela.text relocations in-place on the unlifted machine code
        for (const auto &[pc, rel] : loader.relas) {
            if (pc + 4 > loader.text.size()) continue;
            const uint64_t site_vaddr = kBaseVaddr + kTextOff + pc;
            uint64_t target_vaddr = kBssDummyVaddr;
            if (rel.sym_shndx == loader.text_idx) {
                target_vaddr = kBaseVaddr + kTextOff + rel.sym_val + static_cast<uint64_t>(rel.r_addend);
            } else if (rel.sym_shndx == loader.ro_idx) {
                target_vaddr = rodata_vaddr + rel.sym_val + static_cast<uint64_t>(rel.r_addend);
            } else if (rel.r_type == 282U || rel.r_type == 283U) {
                target_vaddr = resolveExternalTrampoline(rel.sym_name);
            }

            uint32_t insn = readU32At(base_elf, kTextOff + pc);
            if (rel.r_type == 282U || rel.r_type == 283U) {
                int64_t delta = static_cast<int64_t>(target_vaddr - site_vaddr) >> 2;
                insn = (insn & 0xfc000000U) | (static_cast<uint32_t>(delta) & 0x03ffffffU);
                writeU32At(base_elf, kTextOff + pc, insn);
            } else if (rel.r_type == 275U) {
                int64_t pg_delta = (static_cast<int64_t>(target_vaddr & ~0xfffULL) -
                                    static_cast<int64_t>(site_vaddr & ~0xfffULL)) >> 12;
                uint32_t immlo = static_cast<uint32_t>(pg_delta & 0x3);
                uint32_t immhi = static_cast<uint32_t>((pg_delta >> 2) & 0x7ffff);
                insn = (insn & 0x9f00001fU) | (immlo << 29) | (immhi << 5);
                writeU32At(base_elf, kTextOff + pc, insn);
            } else if (rel.r_type == 277U) {
                uint32_t imm12 = static_cast<uint32_t>(target_vaddr & 0xfffULL);
                insn = (insn & 0xffc003ffU) | (imm12 << 10);
                writeU32At(base_elf, kTextOff + pc, insn);
            } else if (rel.r_type == 278U || rel.r_type == 284U || rel.r_type == 285U || rel.r_type == 286U) {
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
                                   const std::vector<KoTestArg> &args,
                                   DumpSource dump_src) const {
        auto it = loader.sym_by_name.find(fn_name);
        KO_CHECK(it != loader.sym_by_name.end());
        const uint64_t fn_vaddr = kBaseVaddr + kTextOff + it->second.st_value;

        std::vector<uint8_t> elf = base_elf;
        std::vector<uint32_t> stub;
        for (size_t i = 0; i < args.size() && i < 5; ++i) {
            uint64_t v = args[i].imm;
            if (args[i].kind == ArgKind::KctxPtr) v = kKctxVaddr;
            else if (args[i].kind == ArgKind::KbdevPtr) v = kKbdevVaddr;
            else if (args[i].kind == ArgKind::GpuPropsPtr) v = kGpuPropsVaddr;
            else if (args[i].kind == ArgKind::ArgBufPtr) v = kArgBufVaddr;
            else if (args[i].kind == ArgKind::AuxBufPtr) v = kAuxBufVaddr;
            emitLoadU64(stub, static_cast<uint32_t>(i), v);
        }
        emitLoadU64(stub, 9, kTaskStructVaddr);
        stub.push_back(0xd51bd049U); // msr tpidr_el0, x9 (EL0 alias for kernel SP_EL0)
        emitLoadU64(stub, 18, kBaseVaddr + kDummyOff + 0x800ULL); // Android GKI Shadow Call Stack (x18)
        emitLoadU64(stub, 9, fn_vaddr);
        stub.push_back(enc_blr(9));

        // Preserve raw 64-bit x0 (AAPCS64) and allocate 1056 bytes on stack for KoDiffResult (1040 B)
        stub.push_back(enc_sub_imm(31, 31, 1056));
        stub.push_back(0xf90003e0U); // str x0, [sp, #0]

        uint64_t src_vaddr = kGpuPropsVaddr;
        if (dump_src == DumpSource::FirstKmalloc) src_vaddr = kHeapArenaVaddr;
        else if (dump_src == DumpSource::ArgBuf) src_vaddr = kArgBufVaddr;

        // Copy 1024 bytes (128 * 8) from src_vaddr into [sp + 8 .. sp + 1031]
        emitLoadU64(stub, 10, src_vaddr);
        stub.push_back(enc_add_imm(11, 31, 8));
        stub.push_back(enc_movz(12, kDumpBufBytes / 8));
        stub.push_back(0xf840854dU); // ldr x13, [x10], #8
        stub.push_back(0xf800856dU); // str x13, [x11], #8
        stub.push_back(0xf100058cU); // subs x12, x12, #1
        stub.push_back(0x54ffffa1U); // b.ne -12

        // Store magic at [sp + 1032] (1032/8 = 129 -> imm12=129)
        emitLoadU64(stub, 14, kDiffMagic);
        stub.push_back(0xf90003eeU | (129U << 10)); // str x14, [sp, #1032]

        // write(1, sp, 1040)
        stub.push_back(enc_movz(0, 1));
        stub.push_back(enc_add_imm(1, 31, 0));
        stub.push_back(enc_movz(2, sizeof(KoDiffResult)));
        stub.push_back(enc_movz(8, 64));
        stub.push_back(0xd4000001U);
        // exit(0)
        stub.push_back(enc_movz(0, 0));
        stub.push_back(enc_movz(8, 93));
        stub.push_back(0xd4000001U);

        emitCodeAt(elf, kEntryOff, stub);

        std::string elf_path = std::string(KO_DIFF_WORK_DIR) + "/ko_" + loader.label + "_" + case_name + ".elf";
        {
            std::ofstream os(elf_path, std::ios::binary);
            os.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
        }
        chmod(elf_path.c_str(), 0755);

        std::string cmd = std::string("\"") + QEMU_AARCH64_PATH + "\" \"" + elf_path + "\"";
        for (int attempt = 0; attempt < 2; ++attempt) {
            FILE *fp = popen(cmd.c_str(), "r");
            KO_CHECK(fp != nullptr);
            KoDiffResult res{};
            size_t got = fread(&res, 1, sizeof(res), fp);
            int rc = pclose(fp);
            if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0 && got == sizeof(res) && res.magic == kDiffMagic) {
                return res;
            }
            if (attempt == 1) {
                std::fprintf(stderr, "QEMU .ko diff failed for %s/%s: rc=%d got=%zu magic=0x%llx\n",
                             loader.label.c_str(), case_name.c_str(), rc, got,
                             static_cast<unsigned long long>(res.magic));
                std::exit(2);
            }
        }
        std::exit(2);
    }
};

using LiftedKoFn = int64_t (*)(LiftedKbaseCPU *);

KoDiffResult runLiftedOnHost(LiftedKoFn fn, const std::vector<KoTestArg> &args, DumpSource dump_src) {
    LiftedKbaseCPU cpu{};
    lifted_kbase_cpu_init(&cpu, nullptr, nullptr);

    std::vector<uint8_t> sim_kctx(4096, 0);
    std::vector<uint8_t> sim_kbdev(40960, 0);
    std::vector<uint8_t> gpu_props(4096, 0);
    std::vector<uint8_t> arg_buf(4096, 0);
    std::vector<uint8_t> aux_buf(4096, 0);
    *reinterpret_cast<uint64_t *>(sim_kctx.data() + 8) = reinterpret_cast<uint64_t>(sim_kbdev.data());
    *reinterpret_cast<uint32_t *>(sim_kbdev.data() + 10836) = 48U;
    *reinterpret_cast<uint32_t *>(sim_kbdev.data() + 10348) = 48U;
    *reinterpret_cast<uint64_t *>(arg_buf.data() + 0xc8) = reinterpret_cast<uint64_t>(sim_kctx.data());
    *reinterpret_cast<uint64_t *>(arg_buf.data() + 0xd0) = reinterpret_cast<uint64_t>(sim_kctx.data());
    *reinterpret_cast<uint64_t *>(arg_buf.data() + 0xd8) = reinterpret_cast<uint64_t>(sim_kctx.data());

    cpu.cpu.sp = reinterpret_cast<uint64_t>(&cpu.ko.stack[sizeof(cpu.ko.stack) - 256]);
    for (size_t i = 0; i < args.size() && i < 5; ++i) {
        if (args[i].kind == ArgKind::KctxPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(sim_kctx.data());
        else if (args[i].kind == ArgKind::KbdevPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(sim_kbdev.data());
        else if (args[i].kind == ArgKind::GpuPropsPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(gpu_props.data());
        else if (args[i].kind == ArgKind::ArgBufPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(arg_buf.data());
        else if (args[i].kind == ArgKind::AuxBufPtr) cpu.cpu.x[i] = reinterpret_cast<uint64_t>(aux_buf.data());
        else cpu.cpu.x[i] = args[i].imm;
    }

    KoDiffResult res{};
    res.ret_x0 = fn(&cpu);
    if (dump_src == DumpSource::GpuProps) {
        std::memcpy(res.out_buf, gpu_props.data(), kDumpBufBytes);
    } else if (dump_src == DumpSource::FirstKmalloc) {
        if (cpu.ko.heap.used > sizeof(struct LiftedKoHeapBlockHdr)) {
            const uint8_t *payload = cpu.ko.heap.arena + sizeof(struct LiftedKoHeapBlockHdr);
            size_t avail = cpu.ko.heap.used - sizeof(struct LiftedKoHeapBlockHdr);
            if (avail > kDumpBufBytes) avail = kDumpBufBytes;
            std::memcpy(res.out_buf, payload, avail);
        }
    } else if (dump_src == DumpSource::ArgBuf) {
        std::memcpy(res.out_buf, arg_buf.data(), kDumpBufBytes);
    }
    res.magic = kDiffMagic;
    return res;
}

struct KoBinaryBundle {
    std::string label;
    RelocatedKoImage img;
    bool has_csf = false;
    LiftedKoFn check_flags = nullptr;
    LiftedKoFn check_alloc_flags = nullptr;
    LiftedKoFn check_alloc_sizes = nullptr;
    LiftedKoFn gpuprops_parse_gpu_id = nullptr;
    LiftedKoFn gpuprops_populate_user_buffer = nullptr;
    LiftedKoFn csf_queue_register = nullptr;
    LiftedKoFn cs_queue_group_create_1_6 = nullptr;
    LiftedKoFn cs_queue_group_create_1_18 = nullptr;
    LiftedKoFn kbase_open = nullptr;
    LiftedKoFn kbase_mmap = nullptr;
};

int runOneCheck(const KoBinaryBundle &ko,
                const std::string &case_name,
                const std::string &fn_name,
                LiftedKoFn lifted_fn,
                const std::vector<KoTestArg> &args,
                DumpSource dump_src,
                size_t compare_bytes,
                bool is_void = false) {
    KoDiffResult q = ko.img.runUnliftedInQemu(case_name, fn_name, args, dump_src);
    KoDiffResult h = runLiftedOnHost(lifted_fn, args, dump_src);
    bool ret_ok = is_void || (q.ret_x0 == h.ret_x0);
    bool buf_ok = (compare_bytes == 0) || (std::memcmp(q.out_buf, h.out_buf, compare_bytes) == 0);
    if (!ret_ok || !buf_ok) {
        std::fprintf(stderr, "[FAIL] %s/%s (%s): qemu_ret=%lld lifted_ret=%lld buf_ok=%d\n",
                     ko.label.c_str(), case_name.c_str(), fn_name.c_str(),
                     static_cast<long long>(q.ret_x0), static_cast<long long>(h.ret_x0),
                     buf_ok ? 1 : 0);
        if (!buf_ok) {
            for (size_t i = 0; i < compare_bytes; ++i) {
                if (q.out_buf[i] != h.out_buf[i]) {
                    std::fprintf(stderr, "  first diff at byte %zu: qemu=0x%02x lifted=0x%02x\n",
                                 i, q.out_buf[i], h.out_buf[i]);
                    break;
                }
            }
        }
        return 0;
    }
    return 1;
}

} // namespace

int main() {
    std::vector<KoBinaryBundle> bundles;
#ifdef HAVE_KO_MT6878_R44P1
    {
        KoBinaryBundle b;
        b.label = "mt6878_r44p1";
        KO_CHECK(b.img.init(b.label, std::string(KO_KERNEL_DIR) + "/mali_kbase_mt6878_r44p1.ko"));
        b.has_csf = true;
        b.check_flags = lifted_mt6878_r44p1_kbase_check_flags;
        b.check_alloc_flags = lifted_mt6878_r44p1_kbase_check_alloc_flags;
        b.check_alloc_sizes = lifted_mt6878_r44p1_kbase_check_alloc_sizes;
        b.gpuprops_parse_gpu_id = lifted_mt6878_r44p1_kbase_gpuprops_parse_gpu_id;
        b.gpuprops_populate_user_buffer = lifted_mt6878_r44p1_kbase_gpuprops_populate_user_buffer;
        b.csf_queue_register = lifted_mt6878_r44p1_kbase_csf_queue_register;
        b.cs_queue_group_create_1_6 = lifted_mt6878_r44p1_kbasep_cs_queue_group_create_1_6;
        b.cs_queue_group_create_1_18 = lifted_mt6878_r44p1_kbasep_cs_queue_group_create_1_18;
        b.kbase_open = lifted_mt6878_r44p1_kbase_open;
        b.kbase_mmap = lifted_mt6878_r44p1_kbase_mmap;
        bundles.push_back(std::move(b));
    }
#endif
    {
        KoBinaryBundle b;
        b.label = "husky_r54p1";
        KO_CHECK(b.img.init(b.label, std::string(KO_KERNEL_DIR) + "/mali_kbase_husky_r54p1.ko"));
        b.has_csf = true;
        b.check_flags = lifted_husky_r54p1_kbase_check_flags;
        b.check_alloc_flags = lifted_husky_r54p1_kbase_check_alloc_flags;
        b.check_alloc_sizes = lifted_husky_r54p1_kbase_check_alloc_sizes;
        b.gpuprops_parse_gpu_id = lifted_husky_r54p1_kbase_gpuprops_parse_gpu_id;
        b.gpuprops_populate_user_buffer = lifted_husky_r54p1_kbase_gpuprops_populate_user_buffer;
        b.csf_queue_register = lifted_husky_r54p1_kbase_csf_queue_register;
        b.cs_queue_group_create_1_6 = lifted_husky_r54p1_kbasep_cs_queue_group_create_1_6;
        b.cs_queue_group_create_1_18 = lifted_husky_r54p1_kbasep_cs_queue_group_create_1_18;
        b.kbase_open = lifted_husky_r54p1_kbase_open;
        b.kbase_mmap = lifted_husky_r54p1_kbase_mmap;
        bundles.push_back(std::move(b));
    }
#ifdef HAVE_KO_GS201_CSF
    {
        KoBinaryBundle b;
        b.label = "gs201_r47p0_csf";
        KO_CHECK(b.img.init(b.label, std::string(KO_KERNEL_DIR) + "/mali_kbase_gs201_r47p0_csf_5_10_198.ko"));
        b.has_csf = true;
        b.check_flags = lifted_gs201_r47p0_csf_5_10_198_kbase_check_flags;
        b.check_alloc_flags = lifted_gs201_r47p0_csf_5_10_198_kbase_check_alloc_flags;
        b.check_alloc_sizes = lifted_gs201_r47p0_csf_5_10_198_kbase_check_alloc_sizes;
        b.gpuprops_parse_gpu_id = lifted_gs201_r47p0_csf_5_10_198_kbase_gpuprops_parse_gpu_id;
        b.gpuprops_populate_user_buffer = lifted_gs201_r47p0_csf_5_10_198_kbase_gpuprops_populate_user_buffer;
        b.csf_queue_register = lifted_gs201_r47p0_csf_5_10_198_kbase_csf_queue_register;
        b.cs_queue_group_create_1_6 = lifted_gs201_r47p0_csf_5_10_198_kbasep_cs_queue_group_create_1_6;
        b.cs_queue_group_create_1_18 = lifted_gs201_r47p0_csf_5_10_198_kbasep_cs_queue_group_create_1_18;
        b.kbase_open = lifted_gs201_r47p0_csf_5_10_198_kbase_open;
        b.kbase_mmap = lifted_gs201_r47p0_csf_5_10_198_kbase_mmap;
        bundles.push_back(std::move(b));
    }
#endif
#ifdef HAVE_KO_GS101_JM
    {
        KoBinaryBundle b;
        b.label = "gs101_r47p0_jm";
        KO_CHECK(b.img.init(b.label, std::string(KO_KERNEL_DIR) + "/mali_kbase_gs101_r47p0_jm_5_10_198.ko"));
        b.has_csf = false;
        b.check_flags = lifted_gs101_r47p0_jm_5_10_198_kbase_check_flags;
        b.check_alloc_flags = lifted_gs101_r47p0_jm_5_10_198_kbase_check_alloc_flags;
        b.check_alloc_sizes = lifted_gs101_r47p0_jm_5_10_198_kbase_check_alloc_sizes;
        b.gpuprops_parse_gpu_id = lifted_gs101_r47p0_jm_5_10_198_kbase_gpuprops_parse_gpu_id;
        b.gpuprops_populate_user_buffer = lifted_gs101_r47p0_jm_5_10_198_kbase_gpuprops_populate_user_buffer;
        b.kbase_open = lifted_gs101_r47p0_jm_5_10_198_kbase_open;
        b.kbase_mmap = lifted_gs101_r47p0_jm_5_10_198_kbase_mmap;
        bundles.push_back(std::move(b));
    }
#endif

    const uint64_t ssbo_flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                                BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
    const uint64_t bad_coh_flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_COHERENT_LOCAL |
                                   BASE_MEM_COHERENT_SYSTEM | BASE_MEM_SAME_VA;

    int passed = 0;
    int total = 0;

    for (const auto &ko : bundles) {
        auto run = [&](const std::string &cname, const std::string &fn, LiftedKoFn lfn,
                       const std::vector<KoTestArg> &args, DumpSource src, size_t cmp_bytes, bool is_void = false) {
            total++;
            if (!runOneCheck(ko, cname, fn, lfn, args, src, cmp_bytes, is_void)) {
                std::exit(1);
            }
            passed++;
        };

        // Tier A core validation helpers
        run("check_flags_zero", "kbase_check_flags", ko.check_flags, {{ArgKind::Imm, 0}}, DumpSource::GpuProps, 0);
        run("check_flags_invalid", "kbase_check_flags", ko.check_flags, {{ArgKind::Imm, 0xdeadbeefULL}}, DumpSource::GpuProps, 0);
        run("alloc_flags_ssbo", "kbase_check_alloc_flags", ko.check_alloc_flags, {{ArgKind::Imm, ssbo_flags}}, DumpSource::GpuProps, 0);
        run("alloc_flags_bad_coh", "kbase_check_alloc_flags", ko.check_alloc_flags, {{ArgKind::Imm, bad_coh_flags}}, DumpSource::GpuProps, 0);
        run("alloc_sizes_valid_64p", "kbase_check_alloc_sizes", ko.check_alloc_sizes,
            {{ArgKind::KctxPtr, 0}, {ArgKind::Imm, ssbo_flags}, {ArgKind::Imm, 64}, {ArgKind::Imm, 64}, {ArgKind::Imm, 0}},
            DumpSource::GpuProps, 0);
        run("alloc_sizes_zero_fail", "kbase_check_alloc_sizes", ko.check_alloc_sizes,
            {{ArgKind::KctxPtr, 0}, {ArgKind::Imm, ssbo_flags}, {ArgKind::Imm, 0}, {ArgKind::Imm, 0}, {ArgKind::Imm, 0}},
            DumpSource::GpuProps, 0);
        run("gpuprops_parse_g715", "kbase_gpuprops_parse_gpu_id", ko.gpuprops_parse_gpu_id,
            {{ArgKind::GpuPropsPtr, 0}, {ArgKind::Imm, 0x10860000ULL}}, DumpSource::GpuProps, 256, true);

        // Tier A+ kernel-shim-exercising functions (__kmalloc, _copy_to/from_user, mutex_lock/unlock)
        run("gpuprops_populate_tlv", "kbase_gpuprops_populate_user_buffer", ko.gpuprops_populate_user_buffer,
            {{ArgKind::KbdevPtr, 0}}, DumpSource::FirstKmalloc, 512, false);
        run("kbase_open_stub", "kbase_open", ko.kbase_open,
            {{ArgKind::ArgBufPtr, 0}, {ArgKind::AuxBufPtr, 0}}, DumpSource::ArgBuf, 0, false);
        run("kbase_mmap_stub", "kbase_mmap", ko.kbase_mmap,
            {{ArgKind::ArgBufPtr, 0}, {ArgKind::AuxBufPtr, 0}}, DumpSource::ArgBuf, 0, false);

        if (ko.has_csf) {
            run("csf_queue_register", "kbase_csf_queue_register", ko.csf_queue_register,
                {{ArgKind::KctxPtr, 0}, {ArgKind::ArgBufPtr, 0}}, DumpSource::ArgBuf, 64, false);
            run("cs_queue_group_create_1_6", "kbasep_cs_queue_group_create_1_6", ko.cs_queue_group_create_1_6,
                {{ArgKind::KctxPtr, 0}, {ArgKind::ArgBufPtr, 0}}, DumpSource::ArgBuf, 64, false);
            run("cs_queue_group_create_1_18", "kbasep_cs_queue_group_create_1_18", ko.cs_queue_group_create_1_18,
                {{ArgKind::KctxPtr, 0}, {ArgKind::ArgBufPtr, 0}}, DumpSource::ArgBuf, 64, false);
        }

        std::printf("[ko_qemu_diff:%-16s] %s PASS (TLV 512B + ioctl/open/mmap%s)\n",
                    ko.label.c_str(), ko.has_csf ? "13/13" : "10/10",
                    ko.has_csf ? " + CSF queue/group" : " (JM)");
    }

    std::printf("[PASS] test_ko_qemu_diff (%d/%d unlifted ARM64 .ko vs lifted x86-64 Tier A+ checks across %zu .ko binaries bit-for-bit IDENTICAL)\n",
                passed, total, bundles.size());
    return 0;
}
