// Content-addressed SHA-256 object cache for chunked AOT .ll compilation.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>

namespace mali_bionic::lifter {

struct ChunkCacheConfig {
    bool enabled = true;
    std::string cache_dir;
};

// Manages content-addressed compiled chunk objects (<cache_dir>/<sha256>.o).
// Keys mix the cache version tag, active binary identity (GNU Build-ID or
// /proc/self/exe digest + dynamically linked libLLVM Build-ID), active plugin
// name, backend mode, target triple/CPU microarchitecture, codegen fingerprint,
// leaf-safe symbol digest, and exact .ll bytes.
class ChunkCache {
public:
    static constexpr const char* kVersionTag = "mali_bionic_chunk_cache_v56c_1";

    explicit ChunkCache(ChunkCacheConfig cfg);

    bool enabled() const { return cfg_.enabled && !cfg_.cache_dir.empty(); }
    const std::string& dir() const { return cfg_.cache_dir; }

    // Ensures the cache directory exists on disk.
    bool prepare() const;

    // Returns a stable hex fingerprint of the current executable plus any
    // dynamically linked libLLVM shared library (ELF GNU Build-ID when
    // available, falling back to SHA-256 of the binary).
    static const std::string& selfBinaryFingerprint();

    // Returns the active default target triple + CPU microarchitecture key
    // (e.g. "x86_64-pc-linux-gnu/x86-64-v3").
    static std::string defaultTargetArchId();

    // Computes the deterministic 64-hex-char SHA-256 cache key for an IR chunk.
    // Fails closed by returning an empty string if ll_path cannot be opened or read.
    static std::string computeKey(const std::string& ll_path,
                                  uint64_t codegen_fingerprint,
                                  const std::string& leaf_safe_hash,
                                  const std::string& plugin_name = "default",
                                  const std::string& cpu_arch = defaultTargetArchId(),
                                  const std::string& binary_id = selfBinaryFingerprint(),
                                  const std::string& backend_mode = "default");

    // Parses a cross-chunk leaf-safe symbol list and computes its SHA-256 digest.
    static bool loadLeafSafeFile(const std::string& path,
                                 std::unordered_set<std::string>& out_funcs,
                                 std::string& out_hash);

    // Resolves the cache directory for a target object path with optional override.
    static std::string resolveDir(const std::string& obj_path,
                                  const std::string& env_override);

    // Returns the expected cached object path for a key.
    std::string objectPathForKey(const std::string& key) const;

    // Checks for a non-empty cached object; refreshes mtime on hit to defeat
    // background TTL filesystem sweepers.
    bool lookup(const std::string& key, std::string& out_cached_obj_path) const;

    // Refreshes a file's mtime to current wall-clock time.
    static void touchMtime(const std::string& path);

    static bool fileIsNonEmpty(const std::string& path);
    static bool ensureDirExists(const std::string& dir);
    static std::string parentDirOf(const std::string& path);

private:
    ChunkCacheConfig cfg_;
};

} // namespace mali_bionic::lifter
