// Clean host-callback binding contract for mali_bionic_runtime.
// Allows domain runtimes (ddk_compiler, ddk_vulkan_icd) to register their
// allocator, kbase backend, and guest invocation hooks into bionic_runtime
// without duplicating Bionic libc, pthread, errno, or stat emulation.
#pragma once

#include "aot_cpu_state.h"
#include "bionic_stat_abi.hpp"
#include "mali_kbase_backend_abi.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mali_bionic {

struct BionicAllocatorOps {
    uint64_t (*alloc)(size_t size, size_t align) = nullptr;
    uint64_t (*realloc)(uint64_t ptr, size_t size) = nullptr;
    void (*free)(uint64_t ptr) = nullptr;
    bool (*owns)(uint64_t ptr) = nullptr;
};

struct BionicRuntimeBindings {
    BionicAllocatorOps allocator{};
    const MaliKbaseBackendOps* kbase_ops = nullptr;
    bool (*invoke_guest_va)(AOTCPUState* cpu, uint64_t target_va) = nullptr;
};

namespace detail {
inline BionicRuntimeBindings& runtimeBindingsStorage() {
    static BionicRuntimeBindings s_bindings{};
    return s_bindings;
}
} // namespace detail

inline void bindRuntimeCallbacks(const BionicRuntimeBindings& bindings) {
    detail::runtimeBindingsStorage() = bindings;
}

inline const BionicRuntimeBindings& currentRuntimeBindings() {
    return detail::runtimeBindingsStorage();
}

} // namespace mali_bionic
