#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <elf.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "driver_image_locator.hpp"
#include "embedded_guest_image.h"

extern char **environ;

static constexpr uint64_t kMaliGuestDefaultImageBase = 0x400000000ULL;
static constexpr uint64_t kMaliGuestHleTlsDescMagic  = 0xF000FFF4ULL;

uint64_t mali_resolve_glob_dat_symbol(const char *sym_name, int64_t addend) __attribute__((weak));

// Extracted from mali_icd_internal.h: ELF64 guest image & relocation mapper.

struct MaliIcdImageMapper {
    /// Maps a pre-flattened ELF image buffer at `target_base` (with optional minimum size
    /// for static BSS tail seeding). Shared by both `ddk_compiler` and `ddk_vulkan_icd`.
    static void *mapLinearImage(uint64_t target_base, const std::vector<uint8_t> &elf_bytes, size_t min_map_size = 0) {
        const size_t img_sz = elf_bytes.size();
        const size_t map_sz = (min_map_size > img_sz) ? min_map_size : img_sz;
        void *mapped = ::mmap(reinterpret_cast<void *>(target_base), map_sz,
                              PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (mapped == MAP_FAILED) {
            if (errno == EEXIST) {
                mapped = reinterpret_cast<void *>(target_base);
            } else {
                mapped = ::mmap(reinterpret_cast<void *>(target_base), map_sz,
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            }
        }
        if (mapped == MAP_FAILED) return nullptr;
        std::memset(mapped, 0, map_sz);
        std::memcpy(mapped, elf_bytes.data(), img_sz);
        return mapped;
    }

    uint8_t* base = nullptr;
    size_t   image_size = 0x04000000;
    std::vector<uint8_t> elf;
    std::string driver_version = "r54p3-00eac0";
    std::string so_path_loaded;
    std::string build_id_hex;
    bool loaded_from_embedded = false;
    bool embedded_text_stripped = false;
    int  embedded_memfd = -1;

    ~MaliIcdImageMapper() {
        if (embedded_memfd >= 0) {
            close(embedded_memfd);
            embedded_memfd = -1;
        }
    }

    static int64_t readSLEB128(const uint8_t* buf, size_t& pos) {
        int64_t res = 0;
        unsigned shift = 0;
        while (true) {
            uint8_t b = buf[pos++];
            res |= static_cast<int64_t>(b & 0x7f) << shift;
            shift += 7;
            if ((b & 0x80) == 0) {
                if (shift < 64 && (b & 0x40)) res |= -(1LL << shift);
                return res;
            }
        }
    }

    bool loadAndRelocate(const char* so_path, uint64_t fixed_base = kMaliGuestDefaultImageBase, size_t map_size = 0x04000000) {
        std::ifstream in(so_path, std::ios::binary);
        if (!in) return false;
        std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        loaded_from_embedded = false;
        embedded_text_stripped = false;
        return loadAndRelocateFromElfBuffer(std::move(buf), so_path, fixed_base, map_size);
    }

    // Decompresses an embedded guest ELF64 payload, optionally verifies its
    // GNU Build-ID and materializes it to an in-memory memfd for JIT mode,
    // then maps and relocates it identically to an on-disk shared library.
    bool loadAndRelocateFromEmbedded(const mali_oracle::EmbeddedImageView& view,
                                     const char* source_label,
                                     const char* expected_build_id_short,
                                     bool allow_mismatch,
                                     bool materialize_for_jit,
                                     uint64_t fixed_base = kMaliGuestDefaultImageBase,
                                     size_t map_size = 0x04000000,
                                     std::string* err_out = nullptr) {
        std::vector<uint8_t> buf;
        std::string derr;
        if (!mali_oracle::decompress_embedded_image(view, buf, &derr)) {
            if (err_out) *err_out = std::string("failed to decompress embedded ") + source_label + ": " + derr;
            return false;
        }
        std::string actual_bid;
        mali_oracle::parse_elf_gnu_build_id(buf.data(), buf.size(), actual_bid);
        if (expected_build_id_short && expected_build_id_short[0] && !allow_mismatch &&
            !mali_oracle::build_id_matches(actual_bid, expected_build_id_short)) {
            if (err_out) {
                *err_out = std::string("embedded ") + source_label + " Build-ID mismatch: got '" +
                           (actual_bid.empty() ? "<none>" : actual_bid) + "', expected prefix '" +
                           expected_build_id_short + "'";
            }
            return false;
        }

        std::string effective_path = std::string("<embedded:") + source_label + ">";
        if (materialize_for_jit && !view.text_stripped) {
            if (embedded_memfd >= 0) {
                close(embedded_memfd);
                embedded_memfd = -1;
            }
            std::string memfd_path;
            std::string merr;
            embedded_memfd = mali_oracle::materialize_elf_to_memfd(buf, source_label, memfd_path, &merr);
            if (embedded_memfd >= 0) {
                effective_path = memfd_path;
            } else {
                std::fprintf(stderr, "[MALI_ICD] Warning: could not materialize embedded %s to memfd (%s); JIT may fail.\n",
                             source_label, merr.c_str());
            }
        }

        loaded_from_embedded = true;
        embedded_text_stripped = view.text_stripped;
        if (!loadAndRelocateFromElfBuffer(std::move(buf), effective_path.c_str(), fixed_base, map_size)) {
            if (err_out) *err_out = std::string("failed to map/relocate embedded ") + source_label;
            return false;
        }
        return true;
    }

    bool loadAndRelocateFromElfBuffer(std::vector<uint8_t>&& elf_buf,
                                      const char* source_label,
                                      uint64_t fixed_base = kMaliGuestDefaultImageBase,
                                      size_t map_size = 0x04000000) {
        so_path_loaded = source_label ? source_label : "";
        image_size = map_size;
        elf = std::move(elf_buf);
        if (elf.size() < 0x1000 || elf[0] != 0x7f || elf[4] != 2) return false;
        mali_oracle::parse_elf_gnu_build_id(elf.data(), elf.size(), build_id_hex);

        for (size_t i = 0; i + 16 < elf.size(); ++i) {
            if (elf[i] == 'r' && elf[i + 1] >= '0' && elf[i + 1] <= '9') {
                size_t j = i + 1;
                while (j < i + 20 && ((elf[j] >= '0' && elf[j] <= '9') || (elf[j] >= 'a' && elf[j] <= 'z') || elf[j] == '-')) j++;
                std::string cand(reinterpret_cast<const char*>(&elf[i]), j - i);
                if (cand.find("p") != std::string::npos && cand.find("-0") != std::string::npos && cand.size() >= 10) {
                    driver_version = cand;
                    break;
                }
            }
        }

        void* mapped = mmap(reinterpret_cast<void*>(fixed_base), image_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (mapped == MAP_FAILED) return false;
        base = static_cast<uint8_t*>(mapped);
        std::memset(base, 0, image_size);

        uint64_t e_phoff = *reinterpret_cast<const uint64_t*>(&elf[0x20]);
        uint16_t e_phentsize = *reinterpret_cast<const uint16_t*>(&elf[0x36]);
        uint16_t e_phnum = *reinterpret_cast<const uint16_t*>(&elf[0x38]);
        for (uint16_t i = 0; i < e_phnum; ++i) {
            const uint8_t* ph = &elf[e_phoff + i * e_phentsize];
            uint32_t p_type = *reinterpret_cast<const uint32_t*>(ph + 0);
            uint64_t p_offset = *reinterpret_cast<const uint64_t*>(ph + 8);
            uint64_t p_vaddr = *reinterpret_cast<const uint64_t*>(ph + 16);
            uint64_t p_filesz = *reinterpret_cast<const uint64_t*>(ph + 32);
            if (p_type == 1 && p_vaddr + p_filesz <= image_size) {
                std::memcpy(base + p_vaddr, &elf[p_offset], p_filesz);
            }
        }

        uint64_t e_shoff = *reinterpret_cast<const uint64_t*>(&elf[0x28]);
        uint16_t e_shentsize = *reinterpret_cast<const uint16_t*>(&elf[0x3a]);
        uint16_t e_shnum = *reinterpret_cast<const uint16_t*>(&elf[0x3c]);
        uint16_t e_shstrndx = *reinterpret_cast<const uint16_t*>(&elf[0x3e]);
        uint64_t shstr_off = *reinterpret_cast<const uint64_t*>(&elf[e_shoff + e_shstrndx * e_shentsize + 24]);

        uint64_t dynsym_off = 0, dynstr_off = 0, relr_off = 0, relr_sz = 0, reladyn_off = 0, reladyn_sz = 0;
        for (uint16_t i = 0; i < e_shnum; ++i) {
            const uint8_t* sh = &elf[e_shoff + i * e_shentsize];
            uint32_t sh_name = *reinterpret_cast<const uint32_t*>(sh + 0);
            uint64_t sh_offset = *reinterpret_cast<const uint64_t*>(sh + 24);
            uint64_t sh_size = *reinterpret_cast<const uint64_t*>(sh + 32);
            const char* sname = reinterpret_cast<const char*>(&elf[shstr_off + sh_name]);
            if (std::strcmp(sname, ".dynsym") == 0) dynsym_off = sh_offset;
            else if (std::strcmp(sname, ".dynstr") == 0) dynstr_off = sh_offset;
            else if (std::strcmp(sname, ".relr.dyn") == 0) { relr_off = sh_offset; relr_sz = sh_size; }
            else if (std::strcmp(sname, ".rela.dyn") == 0) { reladyn_off = sh_offset; reladyn_sz = sh_size; }
            else if (std::strcmp(sname, ".note.gnu.build-id") == 0 && sh_size >= 20) {
                char hexbuf[16];
                std::snprintf(hexbuf, sizeof(hexbuf), "-%02x%02x%02x",
                              elf[sh_offset + 16], elf[sh_offset + 17], elf[sh_offset + 18]);
                driver_version += hexbuf;
            }
        }

        if (relr_off && relr_sz) {
            const uint64_t* relr = reinterpret_cast<const uint64_t*>(&elf[relr_off]);
            size_t relr_count = relr_sz / 8;
            uint64_t where = 0;
            for (size_t i = 0; i < relr_count; ++i) {
                uint64_t e = relr[i];
                if ((e & 1ULL) == 0) {
                    where = e;
                    uint64_t raw_v = *reinterpret_cast<uint64_t*>(base + where) & 0xFFFFFFFFFFFFULL;
                    *reinterpret_cast<uint64_t*>(base + where) = reinterpret_cast<uint64_t>(base) + raw_v;
                    where += 8;
                } else {
                    uint64_t bmap = e >> 1;
                    for (unsigned b = 0; b < 63; ++b) {
                        if ((bmap >> b) & 1ULL) {
                            uint64_t raw_v = *reinterpret_cast<uint64_t*>(base + where + b * 8) & 0xFFFFFFFFFFFFULL;
                            *reinterpret_cast<uint64_t*>(base + where + b * 8) = reinterpret_cast<uint64_t>(base) + raw_v;
                        }
                    }
                    where += 63 * 8;
                }
            }
        }

        uint64_t ext_glob_stub_va = reinterpret_cast<uint64_t>(base + image_size - 0x2000);
        if (reladyn_off && reladyn_sz >= 4 && std::memcmp(&elf[reladyn_off], "APS2", 4) == 0) {
            const uint8_t* aps2 = &elf[reladyn_off];
            size_t pos = 4;
            int64_t num_relocs = readSLEB128(aps2, pos);
            int64_t cur_offset = readSLEB128(aps2, pos);
            int64_t cur_addend = 0;
            int64_t done = 0;
            while (done < num_relocs && pos < reladyn_sz) {
                int64_t group_size = readSLEB128(aps2, pos);
                int64_t group_flags = readSLEB128(aps2, pos);
                int64_t group_off_delta = (group_flags & 2) ? readSLEB128(aps2, pos) : 0;
                int64_t group_info = (group_flags & 1) ? readSLEB128(aps2, pos) : 0;
                if ((group_flags & 8) && (group_flags & 4)) cur_addend += readSLEB128(aps2, pos);
                else if (!(group_flags & 8)) cur_addend = 0;
                for (int64_t g = 0; g < group_size; ++g) {
                    cur_offset += (group_flags & 2) ? group_off_delta : readSLEB128(aps2, pos);
                    uint64_t r_info = (group_flags & 1) ? static_cast<uint64_t>(group_info)
                                                        : static_cast<uint64_t>(readSLEB128(aps2, pos));
                    if ((group_flags & 8) && !(group_flags & 4)) cur_addend += readSLEB128(aps2, pos);
                    uint32_t sym_idx = static_cast<uint32_t>(r_info >> 32);
                    uint32_t r_type = static_cast<uint32_t>(r_info & 0xffffffffU);
                    uint64_t* target = reinterpret_cast<uint64_t*>(base + cur_offset);
                    if (r_type == 1027) {
                        *target = reinterpret_cast<uint64_t>(base) + static_cast<uint64_t>(cur_addend);
                    } else if (r_type == 1031) {
                        target[0] = kMaliGuestHleTlsDescMagic;
                        target[1] = static_cast<uint64_t>(cur_addend);
                    } else if (dynsym_off != 0) {
                        const uint8_t* s = &elf[dynsym_off + sym_idx * 24];
                        uint16_t shndx = *reinterpret_cast<const uint16_t*>(s + 6);
                        uint64_t sval = *reinterpret_cast<const uint64_t*>(s + 8);
                        if (shndx != 0 && sval != 0) {
                            *target = reinterpret_cast<uint64_t>(base) + sval + cur_addend;
                        } else if (shndx == 0 && (r_type == 1025 || r_type == 257)) {
                            uint32_t st_name = *reinterpret_cast<const uint32_t*>(s + 0);
                            const char* sym_name = dynstr_off ? reinterpret_cast<const char*>(&elf[dynstr_off + st_name]) : "";
                            if (uint64_t resolved = mali_resolve_glob_dat_symbol ? mali_resolve_glob_dat_symbol(sym_name, cur_addend) : 0ULL) {
                                *target = resolved;
                            } else if (std::strcmp(sym_name, "__progname") == 0) {
                                static const char* s_mali_progname = "mali_icd";
                                *target = reinterpret_cast<uint64_t>(&s_mali_progname);
                            } else if (std::strcmp(sym_name, "environ") == 0) {
                                *target = reinterpret_cast<uint64_t>(&environ);
                            } else if (std::strcmp(sym_name, "__stack_chk_guard") == 0) {
                                static uint64_t s_mali_stack_guard = 0x595a2b8f4d414c49ULL;
                                *target = reinterpret_cast<uint64_t>(&s_mali_stack_guard);
                            } else {
                                if (const char* log_env = std::getenv("MALI_AOT_ICD_LOG")) {
                                    if (log_env[0] != '0') {
                                        std::fprintf(stderr, "[GLOB_DAT_UNRESOLVED] sym='%s' r_type=%u rva=0x%llx\n",
                                                     sym_name, r_type, static_cast<unsigned long long>(cur_offset));
                                    }
                                }
                                *target = ext_glob_stub_va;
                            }
                        }
                    }
                    done++;
                }
            }
        } else if (reladyn_off && reladyn_sz >= 24) {
            for (size_t pos = reladyn_off; pos + 24 <= reladyn_off + reladyn_sz; pos += 24) {
                uint64_t r_offset = *reinterpret_cast<const uint64_t*>(&elf[pos]);
                uint64_t r_info   = *reinterpret_cast<const uint64_t*>(&elf[pos + 8]);
                int64_t  r_addend = *reinterpret_cast<const int64_t*>(&elf[pos + 16]);
                uint32_t sym_idx  = static_cast<uint32_t>(r_info >> 32);
                uint32_t r_type   = static_cast<uint32_t>(r_info & 0xffffffffU);
                if (r_offset + 8 > image_size) continue;
                uint64_t* target = reinterpret_cast<uint64_t*>(base + r_offset);
                if (r_type == 1027) {
                    *target = reinterpret_cast<uint64_t>(base) + static_cast<uint64_t>(r_addend);
                } else if (r_type == 1031) {
                    target[0] = kMaliGuestHleTlsDescMagic;
                    target[1] = static_cast<uint64_t>(r_addend);
                } else if (dynsym_off && sym_idx > 0) {
                    const uint8_t* s = &elf[dynsym_off + sym_idx * 24];
                    uint16_t shndx = *reinterpret_cast<const uint16_t*>(s + 6);
                    uint64_t sval = *reinterpret_cast<const uint64_t*>(s + 8);
                    if (shndx != 0 && sval != 0) {
                        *target = reinterpret_cast<uint64_t>(base) + sval + static_cast<uint64_t>(r_addend);
                    } else if (shndx == 0 && (r_type == 1025 || r_type == 257)) {
                        uint32_t st_name = *reinterpret_cast<const uint32_t*>(s + 0);
                        const char* sym_name = dynstr_off ? reinterpret_cast<const char*>(&elf[dynstr_off + st_name]) : "";
                        if (uint64_t resolved = mali_resolve_glob_dat_symbol ? mali_resolve_glob_dat_symbol(sym_name, r_addend) : 0ULL) {
                            *target = resolved;
                        } else if (std::strcmp(sym_name, "__progname") == 0) {
                            static const char* s_mali_progname = "mali_icd";
                            *target = reinterpret_cast<uint64_t>(&s_mali_progname);
                        } else if (std::strcmp(sym_name, "environ") == 0) {
                            *target = reinterpret_cast<uint64_t>(&environ);
                        } else if (std::strcmp(sym_name, "__stack_chk_guard") == 0) {
                            static uint64_t s_mali_stack_guard = 0x595a2b8f4d414c49ULL;
                            *target = reinterpret_cast<uint64_t>(&s_mali_stack_guard);
                        } else {
                            if (const char* log_env = std::getenv("MALI_AOT_ICD_LOG")) {
                                if (log_env[0] != '0') {
                                    std::fprintf(stderr, "[GLOB_DAT_UNRESOLVED] sym='%s' r_type=%u rva=0x%llx\n",
                                                 sym_name, r_type, static_cast<unsigned long long>(r_offset));
                                }
                            }
                            *target = ext_glob_stub_va;
                        }
                    }
                }
            }
        }
        return true;
    }

    std::vector<std::pair<const uint8_t*, uint32_t>> findEmbeddedMBS2Blobs() const {
        std::vector<std::pair<const uint8_t*, uint32_t>> blobs;
        for (size_t off = 0; off + 32 < elf.size(); off += 4) {
            if (elf[off] == 'M' && elf[off + 1] == 'B' && elf[off + 2] == 'S' && elf[off + 3] == '2') {
                uint32_t payload_len = *reinterpret_cast<const uint32_t*>(&elf[off + 4]);
                uint32_t ver = *reinterpret_cast<const uint32_t*>(&elf[off + 8]);
                if (ver >= 1 && ver <= 100 && payload_len >= 32 && payload_len <= 16384 &&
                    off + 8 + payload_len <= elf.size() &&
                    std::memcmp(&elf[off + 12], "VEHW", 4) == 0) {
                    blobs.emplace_back(base + off, payload_len + 8);
                }
            }
        }
        return blobs;
    }
};

