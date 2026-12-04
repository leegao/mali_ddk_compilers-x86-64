#include "driver/chunk_cache.hpp"
#include "elf64_image.hpp"
#include "llvm_backend.hpp"
#include "lowering/lowering_pipeline.hpp"

#include <array>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <link.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Config/llvm-config.h"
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
    std::string hex;
    if (mali_bionic::elf::readGnuBuildIdFromFile(path, hex) && !hex.empty()) {
        return "buildid:" + hex;
    }
    return {};
}

// Walks loaded shared objects via dl_iterate_phdr to fingerprint any dynamically
// linked libLLVM*.so* so upgrading libLLVM without relinking bionic2llvm never
// serves stale cached object files.
std::string computeLoadedLlvmFingerprint() {
    struct LlvmSearch {
        std::string path;
    } search;
    dl_iterate_phdr(
        [](struct dl_phdr_info* info, size_t /*size*/, void* data) -> int {
            auto* out = static_cast<LlvmSearch*>(data);
            if (!info || !info->dlpi_name || !info->dlpi_name[0]) return 0;
            if (std::strstr(info->dlpi_name, "libLLVM") != nullptr) {
                out->path = info->dlpi_name;
                return 1;
            }
            return 0;
        },
        &search);
    if (search.path.empty()) {
        return std::string("llvm:static-") + LLVM_VERSION_STRING;
    }
    std::string build_id = readElfGnuBuildId(search.path);
    if (!build_id.empty()) {
        return "llvm:" + build_id;
    }
    llvm::SHA256 hasher;
    if (hashFileInto(hasher, search.path)) {
        return "llvm:sha256:" + bytesToHex(hasher.final());
    }
    return std::string("llvm:path:") + search.path;
}

std::string computeSelfBinaryFingerprintImpl() {
    std::string exe_id = readElfGnuBuildId("/proc/self/exe");
    if (exe_id.empty()) {
        llvm::SHA256 hasher;
        if (hashFileInto(hasher, "/proc/self/exe")) {
            exe_id = "exe:" + bytesToHex(hasher.final());
        } else {
            exe_id = "exe:unknown";
        }
    }
    return exe_id + "+" + computeLoadedLlvmFingerprint();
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

std::string ChunkCache::defaultTargetArchId() {
    const LoweringOptions defaults{};
    const std::string triple = default_host_triple();
    std::string arch = defaults.cpu_arch;
    if (triple.find("aarch64") != std::string::npos || triple.find("arm64") != std::string::npos) {
        if (arch == "x86-64-v3") arch = "generic";
    }
    return triple + "/" + arch;
}

std::string ChunkCache::computeKey(const std::string& ll_path,
                                   uint64_t codegen_fingerprint,
                                   const std::string& leaf_safe_hash,
                                   const std::string& plugin_name,
                                   const std::string& cpu_arch,
                                   const std::string& binary_id,
                                   const std::string& backend_mode) {
    llvm::SHA256 hasher;
    auto feedStr = [&](const std::string& s) {
        hasher.update(llvm::StringRef(s));
        const uint8_t sep = 0;
        hasher.update(llvm::ArrayRef<uint8_t>(&sep, 1));
    };
    feedStr(kVersionTag);
    feedStr(binary_id);
    feedStr(plugin_name);
    feedStr(backend_mode);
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
    std::string parent = parentDirOf(dir);
    if (parent != "." && parent != dir && !ensureDirExists(parent)) {
        return false;
    }
    return mkdir(dir.c_str(), 0755) == 0 || (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
}

} // namespace mali_bionic::lifter
