#ifndef DIFF_RUNNER_DIFF_CASE_H
#define DIFF_RUNNER_DIFF_CASE_H

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DIFF_IMAGE_BASE 0x400000000ULL
#define DIFF_STACK_BASE 0x700000000ULL
#define DIFF_STACK_SIZE 0x00800000ULL
#define DIFF_INIT_SP    0x7007F0000ULL
#define DIFF_TLS_BASE   0x701000000ULL
#define DIFF_TLS_SIZE   0x00010000ULL
#define DIFF_MAX_REGIONS 32

typedef struct DiffCPUState {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t tpidr_el0;
    uint8_t  v[32][16];
} DiffCPUState;

typedef struct DiffMemRegion {
    uint64_t addr;
    size_t   len;
    uint8_t* init_bytes; // NULL for watch-only regions
} DiffMemRegion;

typedef struct DiffArgs {
    const char*   so_path;
    const char*   jit_lib_path;
    const char*   cache_dir;
    uint64_t      rva;
    int           max_funcs;
    int           max_depth;
    DiffCPUState  init_cpu;
    DiffMemRegion regions[DIFF_MAX_REGIONS];
    size_t        num_regions;
} DiffArgs;

static inline int diff_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static inline bool diff_parse_hex_bytes(const char* hex, uint8_t* out, size_t max_len, size_t* out_len) {
    if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex += 2;
    size_t slen = strlen(hex);
    if (slen % 2 != 0) return false;
    size_t n = slen / 2;
    if (n > max_len) return false;
    for (size_t i = 0; i < n; ++i) {
        int hi = diff_hex_val(hex[i * 2]);
        int lo = diff_hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = n;
    return true;
}

static inline bool diff_parse_args(int argc, char** argv, DiffArgs* args) {
    memset(args, 0, sizeof(*args));
    args->max_funcs = 16;
    args->max_depth = 2;
    args->init_cpu.sp = DIFF_INIT_SP;
    args->init_cpu.tpidr_el0 = DIFF_TLS_BASE + 0x1000ULL;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "--so") == 0 && i + 1 < argc) {
            args->so_path = argv[++i];
        } else if (strcmp(a, "--rva") == 0 && i + 1 < argc) {
            args->rva = strtoull(argv[++i], NULL, 16);
        } else if (strcmp(a, "--jit-lib") == 0 && i + 1 < argc) {
            args->jit_lib_path = argv[++i];
        } else if (strcmp(a, "--cache-dir") == 0 && i + 1 < argc) {
            args->cache_dir = argv[++i];
        } else if (strcmp(a, "--max-funcs") == 0 && i + 1 < argc) {
            args->max_funcs = atoi(argv[++i]);
        } else if (strcmp(a, "--max-depth") == 0 && i + 1 < argc) {
            args->max_depth = atoi(argv[++i]);
        } else if (strcmp(a, "--sp") == 0 && i + 1 < argc) {
            args->init_cpu.sp = strtoull(argv[++i], NULL, 0);
        } else if (a[0] == '-' && a[1] == '-' && a[2] == 'x' && i + 1 < argc) {
            int idx = atoi(a + 3);
            if (idx >= 0 && idx < 31) {
                args->init_cpu.x[idx] = strtoull(argv[++i], NULL, 0);
            } else {
                fprintf(stderr, "Invalid GPR option: %s\n", a);
                return false;
            }
        } else if (a[0] == '-' && a[1] == '-' && a[2] == 'v' && i + 1 < argc) {
            int idx = atoi(a + 3);
            const char* hex = argv[++i];
            size_t n = 0;
            if (idx < 0 || idx >= 32 || !diff_parse_hex_bytes(hex, args->init_cpu.v[idx], 16, &n)) {
                fprintf(stderr, "Invalid vector option: %s %s\n", a, hex);
                return false;
            }
        } else if (strcmp(a, "--mem") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = strchr(spec, ':');
            if (!colon || args->num_regions >= DIFF_MAX_REGIONS) {
                fprintf(stderr, "Invalid --mem spec (expected <hex_addr>:<hex_bytes>): %s\n", spec);
                return false;
            }
            uint64_t addr = strtoull(spec, NULL, 16);
            const char* hex = colon + 1;
            size_t slen = strlen(hex);
            if (slen % 2 != 0 || slen == 0) {
                fprintf(stderr, "Invalid --mem hex payload: %s\n", spec);
                return false;
            }
            size_t n = slen / 2;
            uint8_t* buf = (uint8_t*)malloc(n);
            size_t parsed = 0;
            if (!buf || !diff_parse_hex_bytes(hex, buf, n, &parsed)) {
                free(buf);
                fprintf(stderr, "Failed to parse --mem bytes: %s\n", spec);
                return false;
            }
            args->regions[args->num_regions].addr = addr;
            args->regions[args->num_regions].len = parsed;
            args->regions[args->num_regions].init_bytes = buf;
            args->num_regions++;
        } else if (strcmp(a, "--watch") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = strchr(spec, ':');
            if (!colon || args->num_regions >= DIFF_MAX_REGIONS) {
                fprintf(stderr, "Invalid --watch spec (expected <hex_addr>:<dec_len>): %s\n", spec);
                return false;
            }
            uint64_t addr = strtoull(spec, NULL, 16);
            size_t len = (size_t)strtoull(colon + 1, NULL, 0);
            args->regions[args->num_regions].addr = addr;
            args->regions[args->num_regions].len = len;
            args->regions[args->num_regions].init_bytes = NULL;
            args->num_regions++;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", a);
            return false;
        }
    }
    if (!args->so_path || args->rva == 0) {
        fprintf(stderr, "Required: --so <path> --rva <hex>\n");
        return false;
    }
    return true;
}

static inline bool diff_map_fixed(uint64_t base, size_t size, int prot) {
    uint64_t page_base = base & ~0xFFFULL;
    size_t page_end = (size_t)(((base + size) + 0xFFFULL) & ~0xFFFULL);
    size_t map_len = page_end - (size_t)page_base;
    void* p = mmap((void*)(uintptr_t)page_base, map_len, prot,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[DIFF] mmap(0x%" PRIx64 ", 0x%zx) failed: %s\n",
                page_base, map_len, strerror(errno));
        return false;
    }
    return true;
}

// Map all PT_LOAD segments of an AArch64 ELF shared library at image_base and
// apply DT_RELA R_AARCH64_RELATIVE relocations identically on both AOT & QEMU.
static inline bool diff_map_elf_so(const char* path, uint64_t image_base, bool allow_exec) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[DIFF] Failed to open %s: %s\n", path, strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        return false;
    }
    void* raw = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (raw == MAP_FAILED) return false;

    const uint8_t* bytes = (const uint8_t*)raw;
    const Elf64_Ehdr* ehdr = (const Elf64_Ehdr*)bytes;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 || ehdr->e_machine != EM_AARCH64) {
        fprintf(stderr, "[DIFF] %s is not an AArch64 ELF\n", path);
        munmap(raw, (size_t)st.st_size);
        return false;
    }

    const Elf64_Phdr* phdrs = (const Elf64_Phdr*)(bytes + ehdr->e_phoff);
    uint64_t max_vaddr = 0;
    uint64_t dyn_vaddr = 0;
    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type == PT_LOAD) {
            uint64_t end = phdrs[i].p_vaddr + phdrs[i].p_memsz;
            if (end > max_vaddr) max_vaddr = end;
        } else if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_vaddr = phdrs[i].p_vaddr;
        }
    }
    if (max_vaddr == 0) {
        munmap(raw, (size_t)st.st_size);
        return false;
    }

    size_t total_span = (size_t)((max_vaddr + 0xFFFULL) & ~0xFFFULL);
    if (!diff_map_fixed(image_base, total_span, PROT_READ | PROT_WRITE)) {
        munmap(raw, (size_t)st.st_size);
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

    // Apply R_AARCH64_RELATIVE relocations from DT_RELA so .rodata/.data
    // pointers resolve to image_base + addend on both sides.
    if (dyn_vaddr != 0) {
        const Elf64_Dyn* dyn = (const Elf64_Dyn*)(uintptr_t)(image_base + dyn_vaddr);
        uint64_t rela_off = 0, rela_sz = 0;
        for (size_t i = 0; dyn[i].d_tag != DT_NULL; ++i) {
            if (dyn[i].d_tag == DT_RELA) rela_off = dyn[i].d_un.d_ptr;
            else if (dyn[i].d_tag == DT_RELASZ) rela_sz = dyn[i].d_un.d_val;
        }
        if (rela_off != 0 && rela_sz > 0) {
            const Elf64_Rela* relas = (const Elf64_Rela*)(uintptr_t)(image_base + rela_off);
            size_t count = (size_t)(rela_sz / sizeof(Elf64_Rela));
            for (size_t i = 0; i < count; ++i) {
                if (ELF64_R_TYPE(relas[i].r_info) == 1027 /* R_AARCH64_RELATIVE */) {
                    uint64_t* target = (uint64_t*)(uintptr_t)(image_base + relas[i].r_offset);
                    *target = image_base + (uint64_t)relas[i].r_addend;
                }
            }
        }
    }

    if (allow_exec) {
        for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
            if (phdrs[i].p_type != PT_LOAD) continue;
            if (phdrs[i].p_flags & PF_X) {
                uint64_t seg_start = (image_base + phdrs[i].p_vaddr) & ~0xFFFULL;
                uint64_t seg_end = ((image_base + phdrs[i].p_vaddr + phdrs[i].p_memsz) + 0xFFFULL) & ~0xFFFULL;
                mprotect((void*)(uintptr_t)seg_start, (size_t)(seg_end - seg_start),
                         PROT_READ | PROT_WRITE | PROT_EXEC);
            }
        }
    }

    munmap(raw, (size_t)st.st_size);
    return true;
}

static inline bool diff_setup_guest_memory(const DiffArgs* args) {
    if (!diff_map_fixed(DIFF_STACK_BASE, DIFF_STACK_SIZE, PROT_READ | PROT_WRITE)) return false;
    if (!diff_map_fixed(DIFF_TLS_BASE, DIFF_TLS_SIZE, PROT_READ | PROT_WRITE)) return false;

    for (size_t i = 0; i < args->num_regions; ++i) {
        const DiffMemRegion* r = &args->regions[i];
        // Skip mmap if the region falls inside already-mapped stack or image ranges.
        bool in_stack = (r->addr >= DIFF_STACK_BASE && r->addr + r->len <= DIFF_STACK_BASE + DIFF_STACK_SIZE);
        bool in_tls = (r->addr >= DIFF_TLS_BASE && r->addr + r->len <= DIFF_TLS_BASE + DIFF_TLS_SIZE);
        if (!in_stack && !in_tls) {
            if (!diff_map_fixed(r->addr, r->len ? r->len : 4096, PROT_READ | PROT_WRITE)) {
                return false;
            }
        }
        if (r->init_bytes && r->len > 0) {
            memcpy((void*)(uintptr_t)r->addr, r->init_bytes, r->len);
        }
    }
    return true;
}

static inline void diff_write_json_result(FILE* out, const char* backend, uint64_t rva,
                                          const DiffCPUState* st, const DiffArgs* args) {
    fprintf(out, "{\n");
    fprintf(out, "  \"backend\": \"%s\",\n", backend);
    fprintf(out, "  \"rva\": \"0x%" PRIx64 "\",\n", rva);
    fprintf(out, "  \"sp\": \"0x%016" PRIx64 "\",\n", st->sp);
    fprintf(out, "  \"x\": [\n");
    for (int i = 0; i < 31; ++i) {
        fprintf(out, "    \"0x%016" PRIx64 "\"%s\n", st->x[i], (i + 1 < 31) ? "," : "");
    }
    fprintf(out, "  ],\n");
    fprintf(out, "  \"v\": [\n");
    for (int i = 0; i < 32; ++i) {
        fprintf(out, "    \"");
        for (int b = 0; b < 16; ++b) fprintf(out, "%02x", st->v[i][b]);
        fprintf(out, "\"%s\n", (i + 1 < 32) ? "," : "");
    }
    fprintf(out, "  ],\n");
    fprintf(out, "  \"mem\": {\n");
    for (size_t i = 0; i < args->num_regions; ++i) {
        const DiffMemRegion* r = &args->regions[i];
        const uint8_t* ptr = (const uint8_t*)(uintptr_t)r->addr;
        fprintf(out, "    \"0x%" PRIx64 "\": \"", r->addr);
        for (size_t b = 0; b < r->len; ++b) fprintf(out, "%02x", ptr[b]);
        fprintf(out, "\"%s\n", (i + 1 < args->num_regions) ? "," : "");
    }
    fprintf(out, "  }\n");
    fprintf(out, "}\n");
}

#ifdef __cplusplus
}
#endif

#endif // DIFF_RUNNER_DIFF_CASE_H
