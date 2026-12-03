#include "driver/chunk_cache.hpp"

#include <array>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"

namespace mali_bionic::lifter {

namespace {

std::string bytesToHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(len * 2, '0');
    for (size_t i = 0; i < len; ++i) {
        out[2 * i] = kHex[(data[i] >> 4) & 0xfU];
        out[2 * i + 1] = kHex[data[i] & 0xfU];
    }
    return out;
}

std::string bytesToHex(const std::array<uint8_t, 32>& digest) {
    return bytesToHex(digest.data(), digest.size());
}

bool hashFileInto(llvm::SHA256& hasher, const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    char buf[65536];
    while (f) {
        f.read(buf, sizeof(buf));
        std::streamsize n = f.gcount();
        if (n > 0) {
            hasher.update(llvm::ArrayRef<uint8_t>(
                reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n)));
        }
    }
    return !f.bad();
}

std::string readElfGnuBuildId(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return {};
    Elf64_Ehdr ehdr{};
    if (!f.read(reinterpret_cast<char*>(&ehdr), sizeof(ehdr))) return {};
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_phentsize < sizeof(Elf64_Phdr) || ehdr.e_phnum == 0) {
        return {};
    }
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        Elf64_Phdr phdr{};
        f.seekg(static_cast<std::streamoff>(ehdr.e_phoff + static_cast<uint64_t>(i) * ehdr.e_phentsize));
        if (!f.read(reinterpret_cast<char*>(&phdr), sizeof(phdr))) break;
        if (phdr.p_type != PT_NOTE || phdr.p_filesz < sizeof(Elf64_Nhdr) || phdr.p_filesz > (1U << 20)) {
            continue;
        }
        std::vector<uint8_t> note_buf(phdr.p_filesz);
        f.seekg(static_cast<std::streamoff>(phdr.p_offset));
        if (!f.read(reinterpret_cast<char*>(note_buf.data()), static_cast<std::streamsize>(note_buf.size()))) {
            continue;
        }
        size_t off = 0;
        while (off + sizeof(Elf64_Nhdr) <= note_buf.size()) {
            Elf64_Nhdr nhdr{};
            std::memcpy(&nhdr, note_buf.data() + off, sizeof(nhdr));
            off += sizeof(Elf64_Nhdr);
            const size_t name_aligned = (nhdr.n_namesz + 3U) & ~size_t{3U};
            const size_t desc_aligned = (nhdr.n_descsz + 3U) & ~size_t{3U};
            if (off + name_aligned + desc_aligned > note_buf.size()) break;
            if (nhdr.n_type == NT_GNU_BUILD_ID && nhdr.n_namesz == 4 &&
                std::memcmp(note_buf.data() + off, "GNU\0", 4) == 0 && nhdr.n_descsz > 0) {
                return "buildid:" + bytesToHex(note_buf.data() + off + name_aligned, nhdr.n_descsz);
            }
            off += name_aligned + desc_aligned;
        }
    }
    return {};
}

std::string computeSelfBinaryFingerprintImpl() {
    std::string build_id = readElfGnuBuildId("/proc/self/exe");
    if (!build_id.empty()) return build_id;
    llvm::SHA256 hasher;
    if (hashFileInto(hasher, "/proc/self/exe")) {
        return "exe:" + bytesToHex(hasher.final());
    }
    return "exe:unknown";
}

} // namespace

ChunkCache::ChunkCache(ChunkCacheConfig cfg) : cfg_(std::move(cfg)) {}

bool ChunkCache::prepare() const {
    if (!enabled()) return false;
    return ensureDirExists(cfg_.cache_dir);
}

const std::string& ChunkCache::selfBinaryFingerprint() {
    static const std::string kFingerprint = computeSelfBinaryFingerprintImpl();
    return kFingerprint;
}

std::string ChunkCache::computeKey(const std::string& ll_path,
                                   uint64_t codegen_fingerprint,
                                   const std::string& leaf_safe_hash,
                                   const std::string& plugin_name,
                                   const std::string& cpu_arch,
                                   const std::string& binary_id) {
    llvm::SHA256 hasher;
    auto feedStr = [&](const std::string& s) {
        hasher.update(llvm::StringRef(s));
        const uint8_t sep = 0;
        hasher.update(llvm::ArrayRef<uint8_t>(&sep, 1));
    };
    feedStr(kVersionTag);
    feedStr(binary_id);
    feedStr(plugin_name);
    feedStr(cpu_arch);
    hasher.update(llvm::ArrayRef<uint8_t>(
        reinterpret_cast<const uint8_t*>(&codegen_fingerprint), sizeof(codegen_fingerprint)));
    feedStr(leaf_safe_hash);
    if (!hashFileInto(hasher, ll_path)) {
        return {};
    }
    return bytesToHex(hasher.final());
}

bool ChunkCache::loadLeafSafeFile(const std::string& path,
                                  std::unordered_set<std::string>& out_funcs,
                                  std::string& out_hash) {
    std::ifstream in(path);
    if (!in) return false;
    llvm::SHA256 hasher;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        out_funcs.insert(line);
        hasher.update(llvm::StringRef(line));
        const uint8_t nl = '\n';
        hasher.update(llvm::ArrayRef<uint8_t>(&nl, 1));
    }
    out_hash = bytesToHex(hasher.final());
    return true;
}

std::string ChunkCache::resolveDir(const std::string& obj_path,
                                   const std::string& env_override) {
    if (!env_override.empty()) return env_override;
    return parentDirOf(obj_path) + "/.chunk_cache";
}

std::string ChunkCache::objectPathForKey(const std::string& key) const {
    return cfg_.cache_dir + "/" + key + ".o";
}

bool ChunkCache::lookup(const std::string& key, std::string& out_cached_obj_path) const {
    if (!enabled() || key.empty()) return false;
    std::string candidate = objectPathForKey(key);
    if (!fileIsNonEmpty(candidate)) return false;
    touchMtime(candidate);
    out_cached_obj_path = std::move(candidate);
    return true;
}

void ChunkCache::touchMtime(const std::string& path) {
    utimensat(AT_FDCWD, path.c_str(), nullptr, 0);
}

bool ChunkCache::fileIsNonEmpty(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

std::string ChunkCache::parentDirOf(const std::string& path) {
    auto slash = path.find_last_of('/');
    return (slash == std::string::npos) ? std::string(".") : path.substr(0, slash);
}

bool ChunkCache::ensureDirExists(const std::string& dir) {
    if (dir.empty()) return false;
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    return mkdir(dir.c_str(), 0755) == 0 || (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
}

} // namespace mali_bionic::lifter
