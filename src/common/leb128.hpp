// Single bounds-checked LEB128 (ULEB128 / SLEB128) decoder shared across
// mali_elf_image, bionic_runtime, and bionic2llvm.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mali_bionic {

inline uint64_t readUleb128(const uint8_t* data, size_t size, size_t& pos) {
    uint64_t result = 0;
    unsigned shift = 0;
    while (pos < size) {
        const uint8_t b = data[pos++];
        if (shift < 64) {
            result |= static_cast<uint64_t>(b & 0x7FU) << shift;
        }
        if ((b & 0x80U) == 0) break;
        shift += 7;
    }
    return result;
}

inline int64_t readSleb128(const uint8_t* data, size_t size, size_t& pos) {
    uint64_t result = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (pos < size) {
        b = data[pos++];
        if (shift < 64) {
            result |= static_cast<uint64_t>(b & 0x7FU) << shift;
        }
        shift += 7;
        if ((b & 0x80U) == 0) break;
    }
    if (shift < 64 && (b & 0x40U) != 0) {
        result |= (~0ULL << shift);
    }
    return static_cast<int64_t>(result);
}

inline uint64_t readUleb128Ptr(const uint8_t*& p, const uint8_t* end) {
    size_t pos = 0;
    const size_t avail = (p && end && p < end) ? static_cast<size_t>(end - p) : 0;
    const uint64_t val = readUleb128(p, avail, pos);
    p += pos;
    return val;
}

inline int64_t readSleb128Ptr(const uint8_t*& p, const uint8_t* end) {
    size_t pos = 0;
    const size_t avail = (p && end && p < end) ? static_cast<size_t>(end - p) : 0;
    const int64_t val = readSleb128(p, avail, pos);
    p += pos;
    return val;
}

} // namespace mali_bionic
