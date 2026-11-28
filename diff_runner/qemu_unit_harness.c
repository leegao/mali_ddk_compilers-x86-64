// Freestanding AArch64 reference harness for qemu-aarch64-static.
// Compiles with zero libc/sysroot dependencies:
//   clang --target=aarch64-linux-gnu -O2 -nostdlib -static -fuse-ld=lld \
//         qemu_unit_harness.c -o qemu_unit_harness
//   (or aarch64-linux-gnu-gcc -O2 -nostdlib -static qemu_unit_harness.c -o qemu_unit_harness)

#if !defined(__aarch64__)
#error "qemu_unit_harness.c must be compiled for AArch64"
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define DIFF_IMAGE_BASE  0x400000000ULL
#define DIFF_STACK_BASE  0x700000000ULL
#define DIFF_STACK_SIZE  0x00800000ULL
#define DIFF_INIT_SP     0x7007F0000ULL
#define DIFF_TLS_BASE    0x701000000ULL
#define DIFF_TLS_SIZE    0x00010000ULL
#define DIFF_MAX_REGIONS 32

// Linux AArch64 syscall numbers
#define SYS_openat      56
#define SYS_close       57
#define SYS_write       64
#define SYS_fstat       80
#define SYS_exit_group  94
#define SYS_munmap      215
#define SYS_mmap        222
#define SYS_mprotect    226

#define AT_FDCWD        (-100)
#define O_RDONLY        0
#define PROT_READ       1
#define PROT_WRITE      2
#define PROT_EXEC       4
#define MAP_PRIVATE     0x02
#define MAP_FIXED       0x10
#define MAP_ANONYMOUS   0x20

// Minimal ELF64 definitions (avoiding external <elf.h> dependency)
#define PT_LOAD         1
#define PT_DYNAMIC      2
#define PF_X            1
#define DT_NULL         0
#define DT_RELA         7
#define DT_RELASZ       8
#define EM_AARCH64      183
#define R_AARCH64_RELATIVE 1027

typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64_Phdr;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} Elf64_Dyn;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} Elf64_Rela;

// Linux AArch64 struct stat (st_size is at offset 48)
typedef struct {
    uint8_t pad0[48];
    int64_t st_size;
    uint8_t pad1[72];
} LinuxAArch64Stat;

typedef struct {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t tpidr_el0;
    uint8_t  v[32][16];
} DiffCPUState;

typedef struct {
    uint64_t addr;
    size_t   len;
    const char* init_hex; // NULL for watch-only
} DiffMemRegion;

typedef struct {
    const char*   so_path;
    uint64_t      rva;
    DiffCPUState  init_cpu;
    DiffMemRegion regions[DIFF_MAX_REGIONS];
    size_t        num_regions;
} HarnessArgs;

static inline long sys_call6(long num, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = num;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}

static void sys_exit(int code) {
    sys_call6(SYS_exit_group, code, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void write_all(int fd, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        long r = sys_call6(SYS_write, fd, (long)(buf + off), (long)(len - off), 0, 0, 0);
        if (r <= 0) break;
        off += (size_t)r;
    }
}

static size_t c_strlen(const char* s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int c_strcmp(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static const char* c_strchr(const char* s, char c) {
    while (*s) {
        if (*s == c) return s;
        s++;
    }
    return NULL;
}

void* memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void* memset(void* dst, int c, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}

static void write_str(int fd, const char* s) { write_all(fd, s, c_strlen(s)); }

static void write_hex64(int fd, uint64_t v, bool pad16) {
    static const char hex[] = "0123456789abcdef";
    char buf[20];
    buf[0] = '0';
    buf[1] = 'x';
    if (pad16) {
        for (int i = 0; i < 16; ++i) buf[2 + i] = hex[(v >> (60 - i * 4)) & 0xF];
        write_all(fd, buf, 18);
    } else {
        char tmp[16];
        int n = 0;
        if (v == 0) tmp[n++] = '0';
        else {
            while (v) { tmp[n++] = hex[v & 0xF]; v >>= 4; }
        }
        for (int i = 0; i < n; ++i) buf[2 + i] = tmp[n - 1 - i];
        write_all(fd, buf, (size_t)(2 + n));
    }
}

static void write_hex_bytes(int fd, const uint8_t* data, size_t len) {
    static const char hex[] = "0123456789abcdef";
    char buf[256];
    size_t pos = 0;
    for (size_t i = 0; i < len; ++i) {
        buf[pos++] = hex[(data[i] >> 4) & 0xF];
        buf[pos++] = hex[data[i] & 0xF];
        if (pos == sizeof(buf)) {
            write_all(fd, buf, pos);
            pos = 0;
        }
    }
    if (pos) write_all(fd, buf, pos);
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint64_t parse_u64(const char* s, int base) {
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    } else if (base == 0) {
        base = 10;
    }
    while (*s) {
        int d = hex_digit(*s);
        if (d < 0 || d >= base) break;
        v = v * (uint64_t)base + (uint64_t)d;
        s++;
    }
    return v;
}

static bool parse_hex_into(const char* hex, uint8_t* out, size_t max_len, size_t* out_len) {
    if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex += 2;
    size_t slen = c_strlen(hex);
    if (slen % 2 != 0) return false;
    size_t n = slen / 2;
    if (n > max_len) return false;
    for (size_t i = 0; i < n; ++i) {
        int hi = hex_digit(hex[i * 2]);
        int lo = hex_digit(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = n;
    return true;
}

static bool map_fixed(uint64_t base, size_t size, int prot) {
    uint64_t page_base = base & ~0xFFFULL;
    uint64_t page_end = (base + size + 0xFFFULL) & ~0xFFFULL;
    long res = sys_call6(SYS_mmap, (long)page_base, (long)(page_end - page_base),
                         prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (res < 0 && res > -4096) {
        write_str(2, "[QEMU_HARNESS] mmap failed\n");
        return false;
    }
    return true;
}

static bool map_elf_so(const char* path, uint64_t image_base) {
    long fd = sys_call6(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
    if (fd < 0) {
        write_str(2, "[QEMU_HARNESS] failed to open .so\n");
        return false;
    }
    LinuxAArch64Stat st;
    if (sys_call6(SYS_fstat, fd, (long)&st, 0, 0, 0, 0) < 0 || st.st_size < (int64_t)sizeof(Elf64_Ehdr)) {
        sys_call6(SYS_close, fd, 0, 0, 0, 0, 0);
        return false;
    }
    long raw_addr = sys_call6(SYS_mmap, 0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    sys_call6(SYS_close, fd, 0, 0, 0, 0, 0);
    if (raw_addr < 0 && raw_addr > -4096) return false;

    const uint8_t* bytes = (const uint8_t*)(uintptr_t)raw_addr;
    const Elf64_Ehdr* ehdr = (const Elf64_Ehdr*)bytes;
    if (ehdr->e_ident[0] != 0x7f || ehdr->e_ident[1] != 'E' ||
        ehdr->e_ident[2] != 'L'  || ehdr->e_ident[3] != 'F' ||
        ehdr->e_machine != EM_AARCH64) {
        sys_call6(SYS_munmap, raw_addr, st.st_size, 0, 0, 0, 0);
        return false;
    }

    const Elf64_Phdr* phdrs = (const Elf64_Phdr*)(bytes + ehdr->e_phoff);
    uint64_t max_vaddr = 0, dyn_vaddr = 0;
    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type == PT_LOAD) {
            uint64_t end = phdrs[i].p_vaddr + phdrs[i].p_memsz;
            if (end > max_vaddr) max_vaddr = end;
        } else if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_vaddr = phdrs[i].p_vaddr;
        }
    }
    if (max_vaddr == 0 || !map_fixed(image_base, (size_t)max_vaddr, PROT_READ | PROT_WRITE)) {
        sys_call6(SYS_munmap, raw_addr, st.st_size, 0, 0, 0, 0);
        return false;
    }

    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (phdrs[i].p_filesz > 0 && phdrs[i].p_offset + phdrs[i].p_filesz <= (uint64_t)st.st_size) {
            memcpy((void*)(uintptr_t)(image_base + phdrs[i].p_vaddr),
                   bytes + phdrs[i].p_offset,
                   (size_t)phdrs[i].p_filesz);
        }
    }

    if (dyn_vaddr != 0) {
        const Elf64_Dyn* dyn = (const Elf64_Dyn*)(uintptr_t)(image_base + dyn_vaddr);
        uint64_t rela_off = 0, rela_sz = 0;
        for (size_t i = 0; dyn[i].d_tag != DT_NULL; ++i) {
            if (dyn[i].d_tag == DT_RELA) rela_off = dyn[i].d_val;
            else if (dyn[i].d_tag == DT_RELASZ) rela_sz = dyn[i].d_val;
        }
        if (rela_off != 0 && rela_sz > 0) {
            const Elf64_Rela* relas = (const Elf64_Rela*)(uintptr_t)(image_base + rela_off);
            size_t count = (size_t)(rela_sz / sizeof(Elf64_Rela));
            for (size_t i = 0; i < count; ++i) {
                if ((uint32_t)(relas[i].r_info & 0xFFFFFFFFULL) == R_AARCH64_RELATIVE) {
                    uint64_t* target = (uint64_t*)(uintptr_t)(image_base + relas[i].r_offset);
                    *target = image_base + (uint64_t)relas[i].r_addend;
                }
            }
        }
    }

    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD || !(phdrs[i].p_flags & PF_X)) continue;
        uint64_t seg_start = (image_base + phdrs[i].p_vaddr) & ~0xFFFULL;
        uint64_t seg_end = (image_base + phdrs[i].p_vaddr + phdrs[i].p_memsz + 0xFFFULL) & ~0xFFFULL;
        sys_call6(SYS_mprotect, (long)seg_start, (long)(seg_end - seg_start),
                  PROT_READ | PROT_WRITE | PROT_EXEC, 0, 0, 0);
    }

    sys_call6(SYS_munmap, raw_addr, st.st_size, 0, 0, 0, 0);
    return true;
}

__attribute__((used)) static uint64_t g_saved_host_sp = 0;
__attribute__((used)) static DiffCPUState* g_active_state = NULL;
__attribute__((used)) static uint64_t g_active_target = 0;

__attribute__((noinline))
static void diff_invoke_aarch64(DiffCPUState* st, uint64_t target_va) {
    g_active_state = st;
    g_active_target = target_va;
    __asm__ volatile(
        "stp x19, x20, [sp, #-16]!\n\t"
        "stp x21, x22, [sp, #-16]!\n\t"
        "stp x23, x24, [sp, #-16]!\n\t"
        "stp x25, x26, [sp, #-16]!\n\t"
        "stp x27, x28, [sp, #-16]!\n\t"
        "stp x29, x30, [sp, #-16]!\n\t"
        "stp d8,  d9,  [sp, #-16]!\n\t"
        "stp d10, d11, [sp, #-16]!\n\t"
        "stp d12, d13, [sp, #-16]!\n\t"
        "stp d14, d15, [sp, #-16]!\n\t"

        "adrp x9, g_saved_host_sp\n\t"
        "add  x9, x9, :lo12:g_saved_host_sp\n\t"
        "mov  x10, sp\n\t"
        "str  x10, [x9]\n\t"

        "adrp x16, g_active_target\n\t"
        "ldr  x16, [x16, :lo12:g_active_target]\n\t"
        "adrp x17, g_active_state\n\t"
        "ldr  x17, [x17, :lo12:g_active_state]\n\t"

        "ldr  x9, [x17, #248]\n\t"
        "mov  sp, x9\n\t"

        "add  x9, x17, #272\n\t"
        "ldp  q0,  q1,  [x9, #0]\n\t"
        "ldp  q2,  q3,  [x9, #32]\n\t"
        "ldp  q4,  q5,  [x9, #64]\n\t"
        "ldp  q6,  q7,  [x9, #96]\n\t"
        "ldp  q8,  q9,  [x9, #128]\n\t"
        "ldp  q10, q11, [x9, #160]\n\t"
        "ldp  q12, q13, [x9, #192]\n\t"
        "ldp  q14, q15, [x9, #224]\n\t"
        "ldp  q16, q17, [x9, #256]\n\t"
        "ldp  q18, q19, [x9, #288]\n\t"
        "ldp  q20, q21, [x9, #320]\n\t"
        "ldp  q22, q23, [x9, #352]\n\t"
        "ldp  q24, q25, [x9, #384]\n\t"
        "ldp  q26, q27, [x9, #416]\n\t"
        "ldp  q28, q29, [x9, #448]\n\t"
        "ldp  q30, q31, [x9, #480]\n\t"

        "ldp  x0,  x1,  [x17, #0]\n\t"
        "ldp  x2,  x3,  [x17, #16]\n\t"
        "ldp  x4,  x5,  [x17, #32]\n\t"
        "ldp  x6,  x7,  [x17, #48]\n\t"
        "ldp  x8,  x9,  [x17, #64]\n\t"
        "ldp  x10, x11, [x17, #80]\n\t"
        "ldp  x12, x13, [x17, #96]\n\t"
        "ldp  x14, x15, [x17, #112]\n\t"
        "ldp  x18, x19, [x17, #144]\n\t"
        "ldp  x20, x21, [x17, #160]\n\t"
        "ldp  x22, x23, [x17, #176]\n\t"
        "ldp  x24, x25, [x17, #192]\n\t"
        "ldp  x26, x27, [x17, #208]\n\t"
        "ldp  x28, x29, [x17, #224]\n\t"

        "blr  x16\n\t"

        "adrp x17, g_active_state\n\t"
        "ldr  x17, [x17, :lo12:g_active_state]\n\t"
        "stp  x0,  x1,  [x17, #0]\n\t"
        "stp  x2,  x3,  [x17, #16]\n\t"
        "stp  x4,  x5,  [x17, #32]\n\t"
        "stp  x6,  x7,  [x17, #48]\n\t"
        "stp  x8,  x9,  [x17, #64]\n\t"
        "stp  x10, x11, [x17, #80]\n\t"
        "stp  x12, x13, [x17, #96]\n\t"
        "stp  x14, x15, [x17, #112]\n\t"
        "stp  x18, x19, [x17, #144]\n\t"
        "stp  x20, x21, [x17, #160]\n\t"
        "stp  x22, x23, [x17, #176]\n\t"
        "stp  x24, x25, [x17, #192]\n\t"
        "stp  x26, x27, [x17, #208]\n\t"
        "stp  x28, x29, [x17, #224]\n\t"
        "str  x30, [x17, #240]\n\t"
        "mov  x9, sp\n\t"
        "str  x9, [x17, #248]\n\t"

        "add  x9, x17, #272\n\t"
        "stp  q0,  q1,  [x9, #0]\n\t"
        "stp  q2,  q3,  [x9, #32]\n\t"
        "stp  q4,  q5,  [x9, #64]\n\t"
        "stp  q6,  q7,  [x9, #96]\n\t"
        "stp  q8,  q9,  [x9, #128]\n\t"
        "stp  q10, q11, [x9, #160]\n\t"
        "stp  q12, q13, [x9, #192]\n\t"
        "stp  q14, q15, [x9, #224]\n\t"
        "stp  q16, q17, [x9, #256]\n\t"
        "stp  q18, q19, [x9, #288]\n\t"
        "stp  q20, q21, [x9, #320]\n\t"
        "stp  q22, q23, [x9, #352]\n\t"
        "stp  q24, q25, [x9, #384]\n\t"
        "stp  q26, q27, [x9, #416]\n\t"
        "stp  q28, q29, [x9, #448]\n\t"
        "stp  q30, q31, [x9, #480]\n\t"

        "adrp x9, g_saved_host_sp\n\t"
        "ldr  x10, [x9, :lo12:g_saved_host_sp]\n\t"
        "mov  sp, x10\n\t"
        "ldp  d14, d15, [sp], #16\n\t"
        "ldp  d12, d13, [sp], #16\n\t"
        "ldp  d10, d11, [sp], #16\n\t"
        "ldp  d8,  d9,  [sp], #16\n\t"
        "ldp  x29, x30, [sp], #16\n\t"
        "ldp  x27, x28, [sp], #16\n\t"
        "ldp  x25, x26, [sp], #16\n\t"
        "ldp  x23, x24, [sp], #16\n\t"
        "ldp  x21, x22, [sp], #16\n\t"
        "ldp  x19, x20, [sp], #16\n\t"
        :
        :
        : "memory", "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
          "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18",
          "cc"
    );
}

static int harness_main(int argc, char** argv) {
    HarnessArgs args;
    memset(&args, 0, sizeof(args));
    args.init_cpu.sp = DIFF_INIT_SP;
    args.init_cpu.tpidr_el0 = DIFF_TLS_BASE + 0x1000ULL;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (c_strcmp(a, "--so") == 0 && i + 1 < argc) {
            args.so_path = argv[++i];
        } else if (c_strcmp(a, "--rva") == 0 && i + 1 < argc) {
            args.rva = parse_u64(argv[++i], 16);
        } else if ((c_strcmp(a, "--jit-lib") == 0 || c_strcmp(a, "--cache-dir") == 0 ||
                    c_strcmp(a, "--max-funcs") == 0 || c_strcmp(a, "--max-depth") == 0) && i + 1 < argc) {
            ++i; // ignored by QEMU backend
        } else if (c_strcmp(a, "--sp") == 0 && i + 1 < argc) {
            args.init_cpu.sp = parse_u64(argv[++i], 0);
        } else if (a[0] == '-' && a[1] == '-' && a[2] == 'x' && i + 1 < argc) {
            uint64_t idx = parse_u64(a + 3, 10);
            if (idx < 31) args.init_cpu.x[idx] = parse_u64(argv[++i], 0);
        } else if (a[0] == '-' && a[1] == '-' && a[2] == 'v' && i + 1 < argc) {
            uint64_t idx = parse_u64(a + 3, 10);
            size_t n = 0;
            if (idx < 32) parse_hex_into(argv[++i], args.init_cpu.v[idx], 16, &n);
        } else if (c_strcmp(a, "--mem") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = c_strchr(spec, ':');
            if (!colon || args.num_regions >= DIFF_MAX_REGIONS) return 1;
            args.regions[args.num_regions].addr = parse_u64(spec, 16);
            args.regions[args.num_regions].init_hex = colon + 1;
            args.regions[args.num_regions].len = c_strlen(colon + 1) / 2;
            args.num_regions++;
        } else if (c_strcmp(a, "--watch") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = c_strchr(spec, ':');
            if (!colon || args.num_regions >= DIFF_MAX_REGIONS) return 1;
            args.regions[args.num_regions].addr = parse_u64(spec, 16);
            args.regions[args.num_regions].len = (size_t)parse_u64(colon + 1, 0);
            args.regions[args.num_regions].init_hex = NULL;
            args.num_regions++;
        }
    }
    if (!args.so_path || args.rva == 0) {
        write_str(2, "Required: --so <path> --rva <hex>\n");
        return 1;
    }

    if (!map_elf_so(args.so_path, DIFF_IMAGE_BASE)) return 1;
    if (!map_fixed(DIFF_STACK_BASE, DIFF_STACK_SIZE, PROT_READ | PROT_WRITE)) return 1;
    if (!map_fixed(DIFF_TLS_BASE, DIFF_TLS_SIZE, PROT_READ | PROT_WRITE)) return 1;

    for (size_t i = 0; i < args.num_regions; ++i) {
        DiffMemRegion* r = &args.regions[i];
        bool in_stack = (r->addr >= DIFF_STACK_BASE && r->addr + r->len <= DIFF_STACK_BASE + DIFF_STACK_SIZE);
        bool in_tls = (r->addr >= DIFF_TLS_BASE && r->addr + r->len <= DIFF_TLS_BASE + DIFF_TLS_SIZE);
        if (!in_stack && !in_tls) {
            if (!map_fixed(r->addr, r->len ? r->len : 4096, PROT_READ | PROT_WRITE)) return 1;
        }
        if (r->init_hex && r->len > 0) {
            size_t parsed = 0;
            if (!parse_hex_into(r->init_hex, (uint8_t*)(uintptr_t)r->addr, r->len, &parsed)) return 1;
        }
    }

    DiffCPUState cpu = args.init_cpu;
    cpu.pc = DIFF_IMAGE_BASE + args.rva;
    diff_invoke_aarch64(&cpu, DIFF_IMAGE_BASE + args.rva);

    write_str(1, "{\n  \"backend\": \"qemu\",\n  \"rva\": \"");
    write_hex64(1, args.rva, false);
    write_str(1, "\",\n  \"sp\": \"");
    write_hex64(1, cpu.sp, true);
    write_str(1, "\",\n  \"x\": [\n");
    for (int i = 0; i < 31; ++i) {
        write_str(1, "    \"");
        write_hex64(1, cpu.x[i], true);
        write_str(1, (i + 1 < 31) ? "\",\n" : "\"\n");
    }
    write_str(1, "  ],\n  \"v\": [\n");
    for (int i = 0; i < 32; ++i) {
        write_str(1, "    \"");
        write_hex_bytes(1, cpu.v[i], 16);
        write_str(1, (i + 1 < 32) ? "\",\n" : "\"\n");
    }
    write_str(1, "  ],\n  \"mem\": {\n");
    for (size_t i = 0; i < args.num_regions; ++i) {
        DiffMemRegion* r = &args.regions[i];
        write_str(1, "    \"");
        write_hex64(1, r->addr, false);
        write_str(1, "\": \"");
        write_hex_bytes(1, (const uint8_t*)(uintptr_t)r->addr, r->len);
        write_str(1, (i + 1 < args.num_regions) ? "\",\n" : "\"\n");
    }
    write_str(1, "  }\n}\n");
    return 0;
}

__attribute__((used))
static void _start_c(long* sp_ptr) {
    int argc = (int)sp_ptr[0];
    char** argv = (char**)(sp_ptr + 1);
    sys_exit(harness_main(argc, argv));
}

__attribute__((naked, used))
void _start(void) {
    __asm__ volatile(
        "mov x0, sp\n\t"
        "bl _start_c\n\t"
    );
}
