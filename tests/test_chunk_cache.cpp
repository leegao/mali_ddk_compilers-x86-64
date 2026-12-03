// Unit tests for ChunkCache (SHA-256 determinism, fingerprint/binary/plugin/CPU sensitivity,
// fail-closed unreadable file handling, hit/miss, TTL mtime refresh).
#include "driver/chunk_cache.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

using namespace mali_bionic::lifter;

int main() {
    std::string tmp_dir = "/tmp/test_chunk_cache_" + std::to_string(static_cast<long>(getpid()));
    assert(ChunkCache::ensureDirExists(tmp_dir));

    std::string ll_file = tmp_dir + "/chunk_00.ll";
    {
        std::ofstream out(ll_file, std::ios::binary);
        out << "; test IR chunk\ndefine void @f(ptr %c) { ret void }\n";
    }

    // Key determinism across repeated calls
    std::string k1 = ChunkCache::computeKey(ll_file, 0x123456789abcdef0ULL, "leafhash_a");
    std::string k2 = ChunkCache::computeKey(ll_file, 0x123456789abcdef0ULL, "leafhash_a");
    assert(k1.size() == 64);
    assert(k1 == k2);
    assert(!ChunkCache::selfBinaryFingerprint().empty());

    // Key changes when codegen fingerprint, leaf-safe hash, plugin, CPU, or binary ID changes
    std::string k3 = ChunkCache::computeKey(ll_file, 0x123456789abcdef1ULL, "leafhash_a");
    std::string k4 = ChunkCache::computeKey(ll_file, 0x123456789abcdef0ULL, "leafhash_b");
    std::string k5 = ChunkCache::computeKey(ll_file, 0x123456789abcdef0ULL, "leafhash_a", "ddk_vulkan_icd");
    std::string k6 = ChunkCache::computeKey(ll_file, 0x123456789abcdef0ULL, "leafhash_a", "default", "generic");
    std::string k7 = ChunkCache::computeKey(ll_file, 0x123456789abcdef0ULL, "leafhash_a", "default", "x86-64-v3", "buildid:deadbeef");
    assert(k1 != k3);
    assert(k1 != k4);
    assert(k1 != k5);
    assert(k1 != k6);
    assert(k1 != k7);

    // Unreadable .ll file must fail closed (empty key, never hash 0 bytes)
    std::string missing_key = ChunkCache::computeKey(tmp_dir + "/does_not_exist.ll", 0x123456789abcdef0ULL, "leafhash_a");
    assert(missing_key.empty());

    // Leaf-safe file parsing ignores comments/empty lines and produces deterministic hash
    std::string ls_file = tmp_dir + "/leaf_safe.txt";
    {
        std::ofstream out(ls_file);
        out << "# header comment\n\naot_sub_00001000\naot_sub_00002000\n";
    }
    std::unordered_set<std::string> syms;
    std::string lhash;
    assert(ChunkCache::loadLeafSafeFile(ls_file, syms, lhash));
    assert(syms.size() == 2);
    assert(syms.count("aot_sub_00001000") == 1);
    assert(lhash.size() == 64);

    // Cache miss -> populate -> cache hit refreshes mtime (defeating TTL sweeper)
    std::string cache_dir = ChunkCache::resolveDir(tmp_dir + "/r54p3_lifted.o", "");
    ChunkCache cache(ChunkCacheConfig{true, cache_dir});
    assert(cache.prepare());

    std::string hit_path;
    assert(!cache.lookup(k1, hit_path));
    assert(!cache.lookup("", hit_path));

    std::string obj_path = cache.objectPathForKey(k1);
    {
        std::ofstream out(obj_path, std::ios::binary);
        out << "ELF_FAKE_OBJECT_BYTES";
    }
    struct utimbuf old_times{};
    old_times.actime = 1577836800;
    old_times.modtime = 1577836800;
    assert(utime(obj_path.c_str(), &old_times) == 0);

    struct stat st_before{};
    assert(stat(obj_path.c_str(), &st_before) == 0);
    assert(st_before.st_mtime == 1577836800);

    assert(cache.lookup(k1, hit_path));
    assert(hit_path == obj_path);

    struct stat st_after{};
    assert(stat(obj_path.c_str(), &st_after) == 0);
    assert(st_after.st_mtime > st_before.st_mtime);

    // Cleanup
    std::remove(obj_path.c_str());
    std::remove(ll_file.c_str());
    std::remove(ls_file.c_str());
    rmdir(cache_dir.c_str());
    rmdir(tmp_dir.c_str());

    std::printf("[PASS] test_chunk_cache (determinism, binary/plugin/CPU sensitivity, fail-closed missing file, TTL refresh)\n");
    return 0;
}
