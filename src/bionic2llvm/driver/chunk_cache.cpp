#include "driver/chunk_cache.hpp"

#include <array>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"

namespace mali_bionic::lifter {

namespace {

std::string bytesToHex(const std::array<uint8_t, 32>& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out[2 * i] = kHex[(digest[i] >> 4) & 0xfU];
        out[2 * i + 1] = kHex[digest[i] & 0xfU];
    }
    return out;
}

void hashFileInto(llvm::SHA256& hasher, const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    char buf[65536];
    while (f) {
        f.read(buf, sizeof(buf));
        std::streamsize n = f.gcount();
        if (n > 0) {
            hasher.update(llvm::ArrayRef<uint8_t>(
                reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n)));
        }
    }
}

} // namespace

ChunkCache::ChunkCache(ChunkCacheConfig cfg) : cfg_(std::move(cfg)) {}

bool ChunkCache::prepare() const {
    if (!enabled()) return false;
    return ensureDirExists(cfg_.cache_dir);
}

std::string ChunkCache::computeKey(const std::string& ll_path,
                                   uint64_t codegen_fingerprint,
                                   const std::string& leaf_safe_hash) {
    llvm::SHA256 hasher;
    auto feedStr = [&](const char* s) {
        hasher.update(llvm::StringRef(s ? s : ""));
        const uint8_t sep = 0;
        hasher.update(llvm::ArrayRef<uint8_t>(&sep, 1));
    };
    feedStr(kVersionTag);
    hasher.update(llvm::ArrayRef<uint8_t>(
        reinterpret_cast<const uint8_t*>(&codegen_fingerprint), sizeof(codegen_fingerprint)));
    feedStr(leaf_safe_hash.c_str());
    hashFileInto(hasher, ll_path);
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
    if (!enabled()) return false;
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
