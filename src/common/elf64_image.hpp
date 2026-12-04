// Zero-LLVM ELF64 AArch64 image reader, dynamic relocation parser (RELA, DT_RELR,
// Android APS2 packed relocations), GNU Build-ID extractor, and Mali Vulkan HAL
// dispatch table discovery.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mali_bionic::elf {

inline constexpr size_t kElf64EhdrSize = 64;

struct Elf64SectionInfo {
    uint64_t addr = 0;
    uint64_t size = 0;
    uint64_t offset = 0;
    uint32_t type = 0;
    uint64_t flags = 0;
};

struct Elf64GlobDatReloc {
    uint64_t r_offset = 0;
    std::string sym_name;
};

struct Elf64Image {
    // Linearized PT_LOAD image in guest RVA space (0 .. max(p_vaddr + p_memsz)).
    std::vector<uint8_t> elf;

    // Sections indexed by name (e.g. ".text", ".rodata", ".data.rel.ro").
    std::unordered_map<std::string, Elf64SectionInfo> sections;

    // Defined dynamic symbols (name -> RVA).
    std::unordered_map<std::string, uint64_t> addr_by_name;

    // R_AARCH64_RELATIVE / DT_RELR / APS2 data slots (slot_rva -> target_rva).
    std::set<uint64_t> relocated_data_slots;

    // R_AARCH64_GLOB_DAT relocations.
    std::vector<Elf64GlobDatReloc> glob_dat_relocs;

    // R_AARCH64_JUMP_SLOT relocations (got_rva -> sym_name).
    std::map<uint64_t, std::string> plt_map;

    uint64_t text_start = 0;
    uint64_t text_end = 0;
    uint64_t hmi_rva = 0;
    std::string build_id_hex;

    static bool loadFromFile(const std::string& path, Elf64Image& out, std::string& err);
    static bool loadFromMemory(std::span<const uint8_t> file_bytes, Elf64Image& out, std::string& err);

    bool rvaToOffset(uint64_t rva, size_t& out_off) const;
    bool readU64AtRva(uint64_t rva, uint64_t& out_val) const;
    bool findDynamicSymbol(std::string_view name, uint64_t& out_rva) const;
    const std::string& gnuBuildIdHex() const { return build_id_hex; }
};

struct MaliHalDiscovery {
    uint64_t hmi_rva = 0;
    uint64_t open_fn_rva = 0;
    uint64_t vk_dispatch_table_rva = 0;
    uint64_t vk_dispatch_table_stride = 0;
    uint64_t vk_dispatch_table_count = 0;
    std::vector<std::pair<std::string, uint64_t>> vk_dispatch_entries;
};

// Discovers Android HAL Module Info (HMI->methods->open) and the .data.rel.ro
// Vulkan ICD dispatch table without any LLVM dependency.
bool discoverMaliHalEntries(const Elf64Image& img, MaliHalDiscovery& out);

// Async-signal-safe, allocation-free ELF64 section lookup and PT_LOAD copy helpers
// shared by mali_bionic::debug_line.cpp and mali_guest_image_mapper.cpp.
struct Elf64SectionSpan {
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint64_t offset = 0;
};

bool findElf64SectionByNameNoAlloc(const uint8_t* base, size_t file_size,
                                   const char* section_name,
                                   Elf64SectionSpan& out,
                                   uint16_t* out_e_type = nullptr);

bool copyElf64PtLoadSegmentsNoAlloc(const uint8_t* elf_base, size_t elf_size,
                                    uint8_t* dst_base, size_t dst_size);

// Fast minimal-I/O ELF64 NT_GNU_BUILD_ID extractors (checks PT_NOTE, then SHT_NOTE).
bool readGnuBuildIdFromMemory(std::span<const uint8_t> bytes, std::string& out_hex);
bool readGnuBuildIdFromFile(const std::string& path, std::string& out_hex);


// Canonical ELF64 PT_LOAD segment & section-header views shared by elf_callgraph.cpp.
struct Elf64SegmentInfo {
    uint32_t type = 0;
    uint32_t flags = 0;
    uint64_t offset = 0;
    uint64_t vaddr = 0;
    uint64_t filesz = 0;
    uint64_t memsz = 0;
};

struct Elf64FullSectionInfo {
    std::string name;
    uint32_t type = 0;
    uint64_t flags = 0;
    uint64_t addr = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t link = 0;
    uint32_t info = 0;
    uint64_t addralign = 0;
    uint64_t entsize = 0;
};

bool parseElf64Headers(std::span<const uint8_t> bytes,
                       uint16_t* out_e_type,
                       uint16_t* out_e_machine,
                       std::vector<Elf64SegmentInfo>* out_segments,
                       std::vector<Elf64FullSectionInfo>* out_sections,
                       std::string& err);

// Canonical ELF64 AArch64 ET_REL (.ko) image representation shared by elf_ko_loader.cpp.
struct Elf64RelocSymbol {
    std::string name;
    uint8_t info = 0;
    uint16_t shndx = 0;
    uint64_t value = 0;
    uint64_t size = 0;
};

struct Elf64RelaEntry {
    uint32_t target_section = 0;
    uint64_t offset = 0;
    uint32_t sym_index = 0;
    uint32_t type = 0;
    int64_t addend = 0;
};

struct Elf64RelocatableImage {
    std::vector<uint8_t> raw;
    std::vector<Elf64FullSectionInfo> sections;
    std::vector<Elf64RelocSymbol> symbols;
    std::vector<Elf64RelaEntry> relas;

    int findSectionIndex(std::string_view name) const;
    static bool loadFromFile(const std::string& path, Elf64RelocatableImage& out, std::string& err);
};

} // namespace mali_bionic::elf

