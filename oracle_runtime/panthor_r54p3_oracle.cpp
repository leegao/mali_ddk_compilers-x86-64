#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <signal.h>
#include <execinfo.h>
#include <unistd.h>

#define CMPBE_LAYOUT_R54P3 1
#include "mali_icd_internal.h"
#include "r54p3_cmpbe_boundary.hpp"
#include "cmpbe_chunks.h"

extern "C" {
void disassemble_valhall(FILE *fp, const void *code, size_t size, bool verbose, const cmpbe_chunk_CMMN *ctx);

// Host-side dispatcher (from host_dispatcher.cpp)
int host_dispatch_compile_and_deserialize(AOTCPUState* cpu, uint64_t ctx, uint64_t opts,
                                          const void* spv, size_t spv_len,
                                          const char* stage,
                                          uint64_t* c_str_out,
                                          const cmpbe_chunk_MBS2** mbs2_out);
}

using MaliPltFn = void (*)(AOTCPUState*);
extern "C" MaliPltFn g_aot_plt_table[];
static constexpr uint64_t STOP_MAGIC = 0xF000FFF0ULL;

extern "C" {
int mali_kbase_emu_open_direct(const char*, int) { return -1; }
int mali_kbase_emu_close_direct(int) { return 0; }
int mali_kbase_emu_ioctl_direct(int, unsigned long, void*) { return -1; }
void* mali_kbase_emu_mmap_direct(void*, size_t, int, int, int, off_t) { return (void*)-1; }
int mali_kbase_emu_munmap_direct(void*, size_t) { return 0; }
ssize_t mali_kbase_emu_read_direct(int, void*, size_t) { return -1; }
int mali_kbase_emu_poll_direct(void*, unsigned long, int) { return 0; }
int mali_kbase_emu_fstat_direct(int, struct stat*) { return -1; }
int mali_kbase_emu_stat_direct(const char*, struct stat*) { return -1; }
int mali_kbase_emu_access_direct(const char*, int) { return -1; }
void mali_kbase_emu_register_csf_job_hook(mali_kbase_emu_csf_job_hook_fn, void*) {}

void __mali_hook_vkQueuePresentKHR(AOTCPUState*) {}
void __mali_hook_vkCreateWaylandSurfaceKHR(AOTCPUState*) {}
void __mali_hook_vkCreateXlibSurfaceKHR(AOTCPUState*) {}
void __mali_hook_vkCreateXcbSurfaceKHR(AOTCPUState*) {}
}

std::vector<uint32_t> ValhallISAToSpirvTranslator::translateObjcToSpirv(const uint64_t*, size_t, std::vector<ValhallDecodedInstr>*) {
    return {};
}

struct LibcxxString {
    uint64_t w0, w1, w2;
    bool isLong() const { return (w0 & 1ULL) != 0; }
    size_t size() const { return isLong() ? static_cast<size_t>(w1) : static_cast<size_t>((reinterpret_cast<const uint8_t*>(this)[0]) >> 1); }
    const char* c_str() const { return isLong() ? reinterpret_cast<const char*>(w2) : (reinterpret_cast<const char*>(this) + 1); }
    void destroy() { if (isLong() && w2) std::free(reinterpret_cast<void*>(w2)); w0 = w1 = w2 = 0; }
    void setFromSpan(const char* src, size_t len) {
        std::string tmp(src ? src : "", len);
        destroy();
        if (len <= 22) {
            uint8_t* b = reinterpret_cast<uint8_t*>(this);
            b[0] = static_cast<uint8_t>(len << 1);
            if (len > 0) std::memcpy(b + 1, tmp.data(), len);
            b[1 + len] = '\0';
        } else {
            size_t cap = (len + 16) & ~15ULL;
            if ((cap & 1ULL) == 0) cap |= 1ULL;
            char* buf = static_cast<char*>(std::malloc(cap + 1));
            std::memcpy(buf, tmp.data(), len);
            buf[len] = '\0';
            w0 = cap | 1ULL; w1 = len; w2 = reinterpret_cast<uint64_t>(buf);
        }
    }
    std::string toStdString() const { return std::string(c_str(), size()); }
};

static void shim_str_append_n(AOTCPUState* st) {
    auto* s = reinterpret_cast<LibcxxString*>(st->x[0]);
    std::string cur = s->toStdString();
    cur.append(reinterpret_cast<const char*>(st->x[1]), st->x[2]);
    s->setFromSpan(cur.data(), cur.size());
}
static void shim_str_assign_str(AOTCPUState* st) {
    auto* dst = reinterpret_cast<LibcxxString*>(st->x[0]);
    const auto* src = reinterpret_cast<const LibcxxString*>(st->x[1]);
    if (dst != src) dst->setFromSpan(src->c_str(), src->size());
}
static void shim_new_aligned(AOTCPUState* st) {
    size_t sz = std::max<size_t>(st->x[0], 16);
    size_t align = std::max<size_t>(st->x[1], sizeof(void*));
    void* p = nullptr;
    if (posix_memalign(&p, align, sz) != 0) p = std::calloc(1, sz);
    else std::memset(p, 0, sz);
    st->x[0] = reinterpret_cast<uint64_t>(p);
}

static void on_segv(int sig) {
    void* bt[32]; int n = backtrace(bt, 32);
    std::fprintf(stderr, "CRASH sig=%d\n", sig);
    backtrace_symbols_fd(bt, n, 2);
    _exit(128 + sig);
}
int main(int argc, char** argv) {
    signal(SIGSEGV, on_segv);
    std::string spirv_path;
    std::string stage_str = "fragment";
    std::string dump_mbs2_path;
    bool print_mbs2 = false;
    uint32_t gpu_id = 0x1c0000;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--spirv" && i + 1 < argc) spirv_path = argv[++i];
        else if (a == "--stage" && i + 1 < argc) stage_str = argv[++i];
        else if (a == "--mbs2") print_mbs2 = true;
        else if (a == "--dump-mbs2" && i + 1 < argc) dump_mbs2_path = argv[++i];
        else if (spirv_path.empty() && a[0] != '-') spirv_path = a;
    }
    if (spirv_path.empty()) {
        std::cerr << "Usage: " << argv[0] << " --spirv <shader.spv> [--stage vertex|fragment|compute|...] [--mbs2] [--dump-mbs2 <out.mbs2>]\n";
        return 1;
    }
    std::ifstream in(spirv_path, std::ios::binary);
    if (!in) {
        std::cerr << "ERROR: cannot open " << spirv_path << "\n";
        return 1;
    }
    std::vector<uint8_t> spv((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto& rt = g_aot_rt;
    if (!rt.ensureInitialized()) {
        std::cerr << "ERROR: panthor2kbase AOT runtime failed to load libGLES_mali.so\n";
        return 1;
    }
    // Patch missing libc++ PLT entries in g_aot_plt_table
    g_aot_plt_table[49]  = shim_str_append_n;
    g_aot_plt_table[63]  = shim_str_assign_str;
    g_aot_plt_table[159] = shim_new_aligned;

    std::fprintf(stderr, "After ensureInitialized\n");
    alignas(16) uint8_t opts[256]{};
    alignas(16) uint8_t ctx[512]{};
    *reinterpret_cast<uint64_t*>(ctx + 0x78) = IMAGE_BASE + 0x01adf470ULL;
    *reinterpret_cast<uint64_t*>(ctx + 0x80) = IMAGE_BASE + 0x01adf480ULL;
    *reinterpret_cast<uint32_t*>(ctx + 0x98) = gpu_id;
    ctx[0x64] = 1;
    ctx[0xd6] = 1;

    // Single combined call: init options + compile + deserialize, all in
    // guest context. The stream produced by compile contains guest pointers
    // that only deserialize can follow (and only in the same guest context),
    // so they must be called together.
    uint64_t c_str_ptr = 0;
    const cmpbe_chunk_MBS2* mbs2_struct = nullptr;
    AOTCPUState st = rt.cpu;
    int rc = host_dispatch_compile_and_deserialize(
        &st,
        reinterpret_cast<uint64_t>(ctx),
        reinterpret_cast<uint64_t>(opts),
        spv.data(), spv.size(),
        stage_str.c_str(),
        &c_str_ptr,
        &mbs2_struct);

    std::cout << "=== [panthor2kbase AOT+JIT r54p3 Oracle] rc=" << rc
              << " c_str=0x" << std::hex << c_str_ptr
              << " mbs2=0x" << reinterpret_cast<uint64_t>(mbs2_struct) << std::dec << " ===\n";

    if (rc == 0 && (c_str_ptr || mbs2_struct)) {
        const char* c_str = c_str_ptr ? reinterpret_cast<const char*>(c_str_ptr) : "";
        std::string mbs2_c(c_str);
        size_t mbs2_len = mbs2_c.size();
        const uint8_t* mbs2 = reinterpret_cast<const uint8_t*>(mbs2_c.data());
        if (!dump_mbs2_path.empty() && !mbs2_c.empty()) {
            std::ofstream mbs2_out(dump_mbs2_path, std::ios::binary);
            if (mbs2_out) {
                mbs2_out.write(mbs2_c.data(), static_cast<std::streamsize>(mbs2_len));
                std::cout << "=== [Dumped MBS2 Execution Context: " << dump_mbs2_path
                          << " (" << mbs2_len << " bytes)] ===\n";
            }
        }
        if (print_mbs2 && !mbs2_c.empty()) {
            std::cout << "=== [MBS2 Deserialized C Struct] ===\n" << mbs2_c << "\n";
        }
        bool disassembled = false;
        if (mbs2_struct) {
            const cmpbe_chunk_CMMN* cmmn = nullptr;
            if (mbs2_struct->cfra) cmmn = &mbs2_struct->cfra->cmmn;
            else if (mbs2_struct->cver) cmmn = &mbs2_struct->cver->cmmn;
            else if (mbs2_struct->ccom) cmmn = &mbs2_struct->ccom->cmmn;
            else if (mbs2_struct->ctsc) cmmn = &mbs2_struct->ctsc->cmmn;
            else if (mbs2_struct->ctse) cmmn = &mbs2_struct->ctse->cmmn;
            else if (mbs2_struct->cgeo) cmmn = &mbs2_struct->cgeo->cmmn;
            if (cmmn && cmmn->ebin && cmmn->nof_ebin > 0) {
                for (uint32_t ei = 0; ei < cmmn->nof_ebin; ++ei) {
                    const auto& ob = cmmn->ebin[ei].bytecode;
                    if (ob.byte_code && ob.size >= 8) {
                        std::cout << "=== [Valhall ISA (OBJC " << ob.size << " bytes / " << (ob.size / 8) << " instructions)] ===\n";
                        disassemble_valhall(stdout, ob.byte_code, ob.size, true, cmmn);
                        disassembled = true;
                    }
                }
            }
        }
        if (disassembled) {
            return 0;
        }
        // Parse cmpbe_chunk_OBJC entries from the C struct text:
        //   static const uint8_t b_<N>[] = "...";
        //   static const cmpbe_chunk_OBJC OBJC_<N> = { <size>, (uint8_t*)b_<N> };
        auto parse_c_bytes = [](const std::string& s, size_t q0, size_t q1) -> std::vector<uint8_t> {
            std::vector<uint8_t> out;
            for (size_t i = q0; i < q1; ++i) {
                if (s[i] != '\\') {
                    out.push_back(static_cast<uint8_t>(s[i]));
                    continue;
                }
                if (++i >= q1) break;
                char c = s[i];
                if (c == 'x') {
                    unsigned val = 0;
                    for (int k = 0; k < 2 && i + 1 < q1; ++k) {
                        char h = s[i + 1];
                        int d = (h >= '0' && h <= '9') ? (h - '0')
                              : (h >= 'a' && h <= 'f') ? (h - 'a' + 10)
                              : (h >= 'A' && h <= 'F') ? (h - 'A' + 10) : -1;
                        if (d < 0) break;
                        val = (val << 4) | static_cast<unsigned>(d);
                        ++i;
                    }
                    out.push_back(static_cast<uint8_t>(val));
                } else if (c >= '0' && c <= '7') {
                    unsigned val = static_cast<unsigned>(c - '0');
                    for (int k = 0; k < 2 && i + 1 < q1 && s[i + 1] >= '0' && s[i + 1] <= '7'; ++k) {
                        val = (val << 3) | static_cast<unsigned>(s[++i] - '0');
                    }
                    out.push_back(static_cast<uint8_t>(val));
                } else if (c == 'n') out.push_back('\n');
                else if (c == 'r') out.push_back('\r');
                else if (c == 't') out.push_back('\t');
                else if (c == 'a') out.push_back('\a');
                else if (c == 'b') out.push_back('\b');
                else if (c == 'f') out.push_back('\f');
                else if (c == 'v') out.push_back('\v');
                else out.push_back(static_cast<uint8_t>(c));
            }
            return out;
        };
        size_t pos = 0;
        while ((pos = mbs2_c.find("cmpbe_chunk_OBJC OBJC_", pos)) != std::string::npos) {
            size_t eq = mbs2_c.find('{', pos);
            size_t end_brace = mbs2_c.find('}', eq == std::string::npos ? pos : eq);
            if (eq != std::string::npos && end_brace != std::string::npos) {
                std::string init = mbs2_c.substr(eq + 1, end_brace - eq - 1);
                unsigned long chunk_sz = std::strtoul(init.c_str(), nullptr, 0);
                size_t bpos = init.find("b_");
                if (chunk_sz >= 8 && bpos != std::string::npos) {
                    size_t bend = bpos + 2;
                    while (bend < init.size() && std::isdigit(static_cast<unsigned char>(init[bend]))) ++bend;
                    std::string var_decl = "uint8_t " + init.substr(bpos, bend - bpos) + "[] = \"";
                    size_t vpos = mbs2_c.rfind(var_decl, pos);
                    if (vpos != std::string::npos) {
                        size_t q0 = vpos + var_decl.size();
                        size_t q1 = q0;
                        while (q1 < pos && mbs2_c[q1] != '"') {
                            if (mbs2_c[q1] == '\\' && q1 + 1 < pos) q1 += 2;
                            else ++q1;
                        }
                        std::vector<uint8_t> code = parse_c_bytes(mbs2_c, q0, q1);
                        if (code.size() >= chunk_sz) {
                            std::cout << "=== [Valhall ISA (OBJC " << chunk_sz << " bytes / " << (chunk_sz / 8) << " instructions)] ===\n";
                            disassemble_valhall(stdout, code.data(), chunk_sz, true, nullptr);
                        }
                    }
                }
            }
            pos += 16;
        }
        // Fallback: scan for raw binary OBJC chunk if present
        for (size_t off = 0; off + 8 <= mbs2_len; off += 4) {
            if (std::memcmp(mbs2 + off, "OBJC", 4) == 0) {
                uint32_t chunk_sz = *reinterpret_cast<const uint32_t*>(mbs2 + off + 4);
                if (chunk_sz >= 16 && off + 8 + chunk_sz <= mbs2_len) {
                    const uint8_t* code = mbs2 + off + 8;
                    std::cout << "=== [Valhall ISA (OBJC " << chunk_sz << " bytes / " << (chunk_sz / 8) << " instructions)] ===\n";
                    disassemble_valhall(stdout, code, chunk_sz, true, nullptr);
                }
            }
        }
    }
    return (rc == 0) ? 0 : 1;
}
