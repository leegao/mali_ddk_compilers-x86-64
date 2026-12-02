#pragma once

// Quarantined legacy Vulkan ICD handle wrappers still referenced by
// generated/mali_aot_forwarders_autogen.cpp and mali_compiler_runtime_core.cpp.

static inline bool icdHasSidecarSlot(const void* handle) {
    if (!handle) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(handle);
    if (addr < 0x10000ULL || (addr & 0x7ULL) != 0ULL) return false;
    if ((addr & 0xFFFULL) < 64ULL) return false;
    const auto* meta = reinterpret_cast<const uint64_t*>(addr);
    return meta[-3] == MALI_SIDECAR_MAGIC;
}

static inline void icdSetSidecar(void* handle, uint64_t tag, void* sidecar) {
    if (!icdHasSidecarSlot(handle)) return;
    auto* meta = reinterpret_cast<uint64_t*>(handle);
    meta[-2] = tag;
    meta[-1] = reinterpret_cast<uintptr_t>(sidecar);
}

template <typename T>
static inline T* icdGetSidecar(const void* handle, uint64_t tag) {
    if (!icdHasSidecarSlot(handle)) return nullptr;
    const auto* meta = reinterpret_cast<const uint64_t*>(handle);
    if (meta[-2] != tag) return nullptr;
    return reinterpret_cast<T*>(meta[-1]);
}

static inline void* VKAPI_PTR icdSidecarVkAlloc(
    void* pUserData, size_t size, size_t alignment, VkSystemAllocationScope scope) {
    const auto* up = static_cast<const VkAllocationCallbacks*>(pUserData);
    size_t eff_align = (alignment == 0) ? 16 : alignment;
    if ((eff_align & (eff_align - 1)) != 0) {
        size_t p = 16;
        while (p < eff_align) p <<= 1;
        eff_align = p;
    }
    const size_t prefix_step = std::max<size_t>(eff_align, 64);
    const size_t extra = (eff_align <= 2048) ? (prefix_step * 2 + 64) : (eff_align + 64);
    const size_t req_sz = size + extra;
    void* raw = nullptr;
    if (up && up->pfnAllocation) {
        raw = up->pfnAllocation(up->pUserData, req_sz, eff_align, scope);
    } else {
        const size_t aligned_sz = (req_sz + eff_align - 1) & ~(eff_align - 1);
        raw = std::aligned_alloc(eff_align, aligned_sz ? aligned_sz : eff_align);
    }
    if (!raw) return nullptr;
    uintptr_t addr = (reinterpret_cast<uintptr_t>(raw) + 64 + eff_align - 1) &
                     ~static_cast<uintptr_t>(eff_align - 1);
    if (eff_align <= 2048 && (addr & 0xFFFULL) < 64ULL) {
        addr += prefix_step;
    }
    void* ptr = reinterpret_cast<void*>(addr);
    auto* meta = reinterpret_cast<uint64_t*>(ptr);
    meta[-5] = static_cast<uint64_t>(size);
    meta[-4] = reinterpret_cast<uintptr_t>(raw);
    meta[-3] = MALI_SIDECAR_MAGIC;
    meta[-2] = 0ULL;
    meta[-1] = 0ULL;
    return ptr;
}

static inline void VKAPI_PTR icdSidecarVkFree(void* pUserData, void* pMemory) {
    if (!pMemory) return;
    const auto* up = static_cast<const VkAllocationCallbacks*>(pUserData);
    if (icdHasSidecarSlot(pMemory)) {
        auto* meta = reinterpret_cast<uint64_t*>(pMemory);
        void* raw = reinterpret_cast<void*>(meta[-4]);
        meta[-3] = 0ULL;
        if (up && up->pfnFree) {
            up->pfnFree(up->pUserData, raw);
        } else {
            std::free(raw);
        }
        return;
    }
    if (up && up->pfnFree) {
        up->pfnFree(up->pUserData, pMemory);
    } else {
        std::free(pMemory);
    }
}

static inline void* VKAPI_PTR icdSidecarVkRealloc(
    void* pUserData, void* pOriginal, size_t size, size_t alignment, VkSystemAllocationScope scope) {
    if (!pOriginal) return icdSidecarVkAlloc(pUserData, size, alignment, scope);
    if (size == 0) {
        icdSidecarVkFree(pUserData, pOriginal);
        return nullptr;
    }
    if (!icdHasSidecarSlot(pOriginal)) {
        const auto* up = static_cast<const VkAllocationCallbacks*>(pUserData);
        if (up && up->pfnReallocation) {
            return up->pfnReallocation(up->pUserData, pOriginal, size, alignment, scope);
        }
        return std::realloc(pOriginal, size);
    }
    const auto* old_meta = reinterpret_cast<const uint64_t*>(pOriginal);
    const size_t old_size = static_cast<size_t>(old_meta[-5]);
    const uint64_t old_tag = old_meta[-2];
    const uint64_t old_sidecar = old_meta[-1];
    void* next = icdSidecarVkAlloc(pUserData, size, alignment, scope);
    if (!next) return nullptr;
    std::memcpy(next, pOriginal, std::min(old_size, size));
    auto* new_meta = reinterpret_cast<uint64_t*>(next);
    new_meta[-2] = old_tag;
    new_meta[-1] = old_sidecar;
    icdSidecarVkFree(pUserData, pOriginal);
    return next;
}

static inline const VkAllocationCallbacks* icdGetSidecarAllocator(const VkAllocationCallbacks* upstream) {
    static std::mutex s_alloc_mtx;
    static std::vector<std::unique_ptr<VkAllocationCallbacks>> s_upstream_copies;
    static std::vector<std::unique_ptr<VkAllocationCallbacks>> s_wrapper_allocs;
    static VkAllocationCallbacks s_default_alloc = []() {
        VkAllocationCallbacks cb{};
        cb.pUserData = nullptr;
        cb.pfnAllocation = icdSidecarVkAlloc;
        cb.pfnReallocation = icdSidecarVkRealloc;
        cb.pfnFree = icdSidecarVkFree;
        return cb;
    }();
    g_host_vk_allocators.registerCallbacks(&s_default_alloc);
    if (!upstream || !upstream->pfnAllocation) {
        return &s_default_alloc;
    }
    std::lock_guard<std::mutex> lk(s_alloc_mtx);
    for (size_t i = 0; i < s_upstream_copies.size(); ++i) {
        const auto& u = *s_upstream_copies[i];
        if (u.pUserData == upstream->pUserData &&
            u.pfnAllocation == upstream->pfnAllocation &&
            u.pfnReallocation == upstream->pfnReallocation &&
            u.pfnFree == upstream->pfnFree) {
            return s_wrapper_allocs[i].get();
        }
    }
    auto ucopy = std::make_unique<VkAllocationCallbacks>(*upstream);
    auto wrap = std::make_unique<VkAllocationCallbacks>(s_default_alloc);
    wrap->pUserData = ucopy.get();
    if (upstream->pfnInternalAllocation) wrap->pfnInternalAllocation = upstream->pfnInternalAllocation;
    if (upstream->pfnInternalFree) wrap->pfnInternalFree = upstream->pfnInternalFree;
    const VkAllocationCallbacks* ret = wrap.get();
    s_upstream_copies.push_back(std::move(ucopy));
    s_wrapper_allocs.push_back(std::move(wrap));
    return ret;
}

// Dispatchable ICD Handles (MUST start with uintptr_t loader_magic = 0x01CDC0DE)
struct MaliIcdPhysicalDevice {
    uintptr_t loader_magic = ICD_LOADER_MAGIC;
    uint64_t  sidecar_tag = MALI_SIDECAR_TAG_PHYSDEV;
    void*     native_phys_dev = nullptr; // Real VkPhysicalDevice allocated by r54p3_lifted.o
    void*     parent_instance = nullptr;
    uint8_t   aot_internal[2048]{};
    uint8_t   aot_inst_internal[512]{};
    bool      aot_layout_initialized = false;

    void* getAotHandle() {
        if (native_phys_dev) return native_phys_dev;
        initAotInternalLayout();
        return aot_internal;
    }

    void initAotInternalLayout() {
        if (aot_layout_initialized) return;
        std::memset(aot_internal, 0, sizeof(aot_internal));
        std::memset(aot_inst_internal, 0, sizeof(aot_inst_internal));

        uint32_t gpu_product_id = MALI_PROFILE_G615_CSF;
        {
            int mfd = mali_kbase_emu_open_direct("/dev/mali0", 2 /* O_RDWR */);
            if (mfd >= 0) {
                uint8_t tlv[2048]{};
                struct { uint64_t buffer; uint32_t size; uint32_t flags; } gp{reinterpret_cast<uint64_t>(tlv), sizeof(tlv), 0};
                int sz = mali_kbase_emu_ioctl_direct(mfd, 0xc0108003UL /* KBASE_IOCTL_GET_GPUPROPS */, &gp);
                if (sz > 0 && sz <= static_cast<int>(sizeof(tlv))) {
                    size_t off = 0;
                    while (off + 4 <= static_cast<size_t>(sz)) {
                        uint32_t hdr = 0;
                        std::memcpy(&hdr, tlv + off, 4);
                        off += 4;
                        uint32_t prop_id = hdr >> 2;
                        uint32_t vlen = 1U << (hdr & 3U);
                        if (off + vlen > static_cast<size_t>(sz)) break;
                        if (prop_id == 1U /* PRODUCT_ID */ && vlen == 4U) {
                            std::memcpy(&gpu_product_id, tlv + off, 4);
                            break;
                        }
                        off += vlen;
                    }
                }
                mali_kbase_emu_close_direct(mfd);
            }
        }
        uint64_t raw_gpu_id = (static_cast<uint64_t>(gpu_product_id) << 16) | 1ULL;
        const char* gpu_model = "Arm Mali-G615";
        if (gpu_product_id == MALI_PROFILE_G76_JM) gpu_model = "Arm Mali-G76";
        else if (gpu_product_id == MALI_PROFILE_G78_JM) gpu_model = "Arm Mali-G78";
        else if (gpu_product_id == MALI_PROFILE_G925_CSF) gpu_model = "Arm Immortalis-G925";

        // Populate fields relative to aot_internal (x0) so both direct-x0 and (x0+8) AOT functions succeed:
        // Direct-x0 functions (MemoryProperties @ 0x978fe0, QueueFamilyProperties @ 0x97ab30, EnumerateDeviceExtensionProperties @ 0x977140):
        aot_internal[13] = 1U; // sparse binding support -> queueFlags = 0x17
        *reinterpret_cast<uint32_t*>(aot_internal + 48) = 3U; // memoryTypeCount = 3
        *reinterpret_cast<uint32_t*>(aot_internal + 52) = 1U; // memoryHeapCount = 1
        *reinterpret_cast<uint64_t*>(aot_internal + 64) = reinterpret_cast<uint64_t>(aot_inst_internal);
        // 3 Mali memoryTypes at +152 + i*12:
        //   [0]: DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT (0x07)
        //   [1]: DEVICE_LOCAL | HOST_VISIBLE | HOST_CACHED   (0x0B)
        //   [2]: DEVICE_LOCAL | LAZILY_ALLOCATED             (0x11)
        *reinterpret_cast<uint32_t*>(aot_internal + 160 + 0 * 12) = 0x07U;
        *reinterpret_cast<uint32_t*>(aot_internal + 160 + 1 * 12) = 0x0FU;
        *reinterpret_cast<uint32_t*>(aot_internal + 160 + 2 * 12) = 0x11U;
        // 1 MemoryHeap at +712: 8 GiB DEVICE_LOCAL
        *reinterpret_cast<uint64_t*>(aot_internal + 712) = (8ULL << 30);
        *reinterpret_cast<uint32_t*>(aot_internal + 720) = 1U; // VK_MEMORY_HEAP_DEVICE_LOCAL_BIT
        *reinterpret_cast<uint32_t*>(aot_internal + 0x2e0) = 4096U; // buffer alignment in aot_vkGetBufferMemoryRequirements (0x00939670)
        *reinterpret_cast<uint32_t*>(aot_internal + 752) = 0xFFFFFFFFU; // hw extension bitmask + timestampValidBits = 64

        // (x0 + 8) shifted view for aot_vkGetPhysicalDeviceProperties (0x977730 -> 0x977738)
        // We store a second dedicated block at aot_internal + 1024 where base = aot_internal + 1024 + 8:
        uint8_t* pbase = aot_internal + 1024 + 8;
        *reinterpret_cast<uint32_t*>(pbase + 8)  = static_cast<uint32_t>(raw_gpu_id); // deviceID
        *reinterpret_cast<uint32_t*>(pbase + 12) = 0x13B5U; // vendorID (Arm Ltd.)
        *reinterpret_cast<uint32_t*>(pbase + 20) = 65536U;  // maxUniformBufferRange
        *reinterpret_cast<uint32_t*>(pbase + 48) = (54U << 22) | (3U << 12); // driverVersion r54p3
        const uint8_t uuid[16] = {'M','A','L','I','-','G','6','1','5','-','R','5','4','P','3','0'};
        std::memcpy(pbase + 96, uuid, 16);
        // VkPipelineCacheHeaderVersionOne at pbase + 0x70..+0x8f (read by aot_vkCreatePipelineCache / aot_vkGetPipelineCacheData)
        *reinterpret_cast<uint32_t*>(pbase + 0x70) = 32U; // headerSize
        *reinterpret_cast<uint32_t*>(pbase + 0x74) = 1U;  // VK_PIPELINE_CACHE_HEADER_VERSION_ONE
        *reinterpret_cast<uint32_t*>(pbase + 0x78) = 0x13B5U; // vendorID
        *reinterpret_cast<uint32_t*>(pbase + 0x7c) = static_cast<uint32_t>(raw_gpu_id); // deviceID
        std::memcpy(pbase + 0x80, uuid, 16);
        std::snprintf(reinterpret_cast<char*>(pbase + 192), 256,
                      "%s (AOT %s via mali_kbase_emu)",
                      gpu_model,
                      g_aot_rt.mapper.driver_version.c_str());
        std::memcpy(aot_internal + 8 + 192, pbase + 192, 256);
        pbase[745] = 0x80U; // timestampComputeAndGraphics = VK_TRUE
        *reinterpret_cast<float*>(pbase + 748)    = 1000.0f; // timestampPeriod = 1.0 ns
        *reinterpret_cast<uint32_t*>(pbase + 752) = 0xFFFFFFFFU;
        aot_layout_initialized = true;
    }
};

struct MaliIcdInstance {
    uintptr_t                              loader_magic = ICD_LOADER_MAGIC;
    uint64_t                               sidecar_tag = MALI_SIDECAR_TAG_INSTANCE;
    void*                                  native_instance = nullptr;
    MaliIcdPhysicalDevice                  phys_dev{};
    std::vector<void*>                     native_phys_devs;
    std::vector<std::unique_ptr<MaliIcdPhysicalDevice>> extra_phys_devs;

    void* getAotHandle() {
        return native_instance ? native_instance : phys_dev.aot_inst_internal;
    }
};

struct MaliIcdQueue {
    uintptr_t loader_magic = ICD_LOADER_MAGIC;
    uint64_t  sidecar_tag  = MALI_SIDECAR_TAG_QUEUE;
    void*     native_queue = nullptr;
    void*     parent_device = nullptr;
};

struct MaliIcdDevice {
    uintptr_t            loader_magic = ICD_LOADER_MAGIC;
    uint64_t             sidecar_tag = MALI_SIDECAR_TAG_DEVICE;
    void*                native_device = nullptr;
    MaliIcdPhysicalDevice* phys_dev = nullptr;
    MaliIcdQueue         queue{};
    int32_t              mali_fd = 100;
    std::vector<uint8_t> kctx_mem;
    std::vector<uint8_t> aot_cctx_mem;
    std::vector<uint8_t> aot_vk_device_mem;
    std::vector<uint8_t> csg_group_struct;
    std::vector<uint8_t> csi_queue_struct;
    uint64_t             ring_bo_va     = 0;
    uint64_t             doorbell_va    = 0;
    uint64_t             user_input_va  = 0;
    uint64_t             user_output_va = 0;
    uint64_t             ring_write_off = 0;
    uint64_t             cqs_bo_va      = 0;
    uint64_t             srt_bo_va      = 0;
    uint64_t             spd_bo_va      = 0;
    uint64_t             rsd_bo_va      = 0;
    uint64_t             tsd_bo_va      = 0;
    uint64_t             tiler_heap_va  = 0;
    uint8_t              kcpu_queue_id  = 0;
};

static inline MaliIcdInstance* icdGetInstance(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdInstance>(handle, MALI_SIDECAR_TAG_INSTANCE)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdInstance*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_INSTANCE) {
        return const_cast<MaliIcdInstance*>(raw);
    }
    return nullptr;
}

static inline MaliIcdPhysicalDevice* icdGetPhysicalDevice(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdPhysicalDevice>(handle, MALI_SIDECAR_TAG_PHYSDEV)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdPhysicalDevice*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_PHYSDEV) {
        return const_cast<MaliIcdPhysicalDevice*>(raw);
    }
    return nullptr;
}

static inline MaliIcdDevice* icdGetDevice(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdDevice>(handle, MALI_SIDECAR_TAG_DEVICE)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdDevice*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_DEVICE) {
        return const_cast<MaliIcdDevice*>(raw);
    }
    return nullptr;
}

static inline MaliIcdQueue* icdGetQueue(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdQueue>(handle, MALI_SIDECAR_TAG_QUEUE)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdQueue*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_QUEUE) {
        return const_cast<MaliIcdQueue*>(raw);
    }
    return nullptr;
}

struct MaliIcdDeviceMemory {
    uint64_t gpu_va     = 0;
    uint64_t size_bytes = 0;
    uint64_t pages      = 0;
    int      dmabuf_fd  = -1;
};

struct MaliIcdBuffer {
    uint64_t hdr_meta     = 9;     // +0x00: libGLES_mali.so object type = 9 (VkBuffer)
    uint64_t dev_plus_8   = 0;     // +0x08: device + 8
    uint64_t usage        = 0;     // +0x10: 64-bit usage (VkBufferCreateInfo::usage or VkBufferUsageFlags2CreateInfoKHR)
    uint32_t create_flags = 0;     // +0x18: VkBufferCreateFlags
    uint32_t ext_handles  = 0;     // +0x1c: VkExternalMemoryHandleTypeFlags
    uint64_t bound_gpu_va = 0;     // +0x20: GPU VA (read by aot_vkGetBufferDeviceAddress @ 0x009398c0)
    uint64_t size_bytes   = 0;     // +0x28: size in bytes (read by aot_vkGetBufferMemoryRequirements @ 0x00939670)
    uint8_t  is_sparse    = 0;     // +0x30: (flags >> 3) & 1 (read by aot_vkGetBufferMemoryRequirements @ 0x00939670)
    uint8_t  pad31[7]{};           // +0x31..0x37
    uint64_t size         = 0;     // +0x38: alias of size_bytes
    uint64_t reserved40   = 0;     // +0x40
};
static_assert(offsetof(MaliIcdBuffer, bound_gpu_va) == 0x20,
              "MaliIcdBuffer::bound_gpu_va must be at byte offset 0x20 (matching libGLES_mali.so)");
static_assert(offsetof(MaliIcdBuffer, size_bytes) == 0x28,
              "MaliIcdBuffer::size_bytes must be at byte offset 0x28 (matching libGLES_mali.so)");
static_assert(sizeof(MaliIcdBuffer) == 0x48,
              "MaliIcdBuffer must be 0x48 bytes (matching libGLES_mali.so vkCreateBuffer @ 0x009392f0)");

struct MaliIcdShaderModule {
    std::vector<uint32_t> spirv_words;
    std::vector<uint64_t> objc_words;
    uint64_t              aot_shader_module_handle = 0;
    uint64_t              exec_bo_gpu_va           = 0;
    uint8_t               sha1_digest[20]{};
    std::string           deserialized_c_source;
    uint32_t              execution_model          = 0; // 0=Vertex, 4=Fragment, 5=GLCompute
    bool                  has_image_sample         = false;
    bool                  has_ubo_load             = false;
    bool                  has_push_constant        = false;
    bool                  has_const_color          = false;
    bool                  mbs2_compiled            = false;
    float                 const_color[4]           = {1.0f, 1.0f, 1.0f, 1.0f};
};

struct MaliVertexBindingDesc {
    uint32_t binding    = 0;
    uint32_t stride     = 0;
    uint32_t input_rate = 0;
};

struct MaliVertexAttrDesc {
    uint32_t location = 0;
    uint32_t binding  = 0;
    uint32_t format   = 0;
    uint32_t offset   = 0;
};

struct MaliIcdPipeline {
    MaliIcdShaderModule*           shader_mod     = nullptr;
    MaliIcdShaderModule*           vs_mod         = nullptr;
    MaliIcdShaderModule*           fs_mod         = nullptr;
    uint64_t                       exec_bo_gpu_va = 0;
    uint64_t                       fs_exec_bo_va  = 0;
    size_t                         objc_bytes     = 0;
    size_t                         fs_objc_bytes  = 0;
    bool                           is_compute     = true;
    uint64_t                       aot_pipeline_handle = 0;
    uint32_t                       vertex_stride  = 0;
    uint32_t                       topology       = 3; // VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
    uint32_t                       cull_mode      = 0;
    uint32_t                       front_face     = 0;
    uint32_t                       polygon_mode   = 0;
    bool                           depth_test     = true;
    bool                           depth_write    = true;
    uint32_t                       depth_compare  = 1; // VK_COMPARE_OP_LESS
    bool                           blend_enable   = false;
    std::vector<MaliVertexBindingDesc> vertex_bindings;
    std::vector<MaliVertexAttrDesc>    vertex_attrs;
    std::vector<uint32_t>              cs_spirv_words;
    std::vector<uint32_t>              vs_spirv_words;
    std::vector<uint32_t>              fs_spirv_words;
    bool                               has_frag_const = false;
    float                              frag_const_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    bool                               vs_has_ubo = false;
    bool                               fs_has_ubo = false;
    bool                               fs_has_image_sample = false;
};

struct MaliIcdDescriptorSetLayoutBinding {
    uint32_t binding         = 0;
    uint32_t descriptor_type = 0;
    uint32_t count           = 1;
    uint32_t stage_flags     = 0;
};

struct MaliIcdDescriptorSetLayout {
    std::vector<uint8_t>                          aot_handle_mem;
    std::vector<MaliIcdDescriptorSetLayoutBinding> bindings;
};

struct MaliIcdPipelineLayout {
    std::vector<uint8_t>  aot_handle_mem;
    std::vector<uint64_t> set_layouts;
    uint32_t              push_constant_size = 128;
};

struct MaliIcdDescriptorPool {
    uint32_t max_sets   = 4096;
    uint64_t aot_handle = 0;
};

struct MaliIcdCommandPool {
    uint32_t queue_family_index = 0;
    uint32_t flags              = 0;
    uint64_t aot_handle         = 0;
};

struct MaliIcdFence {
    std::vector<uint8_t> aot_fence_mem;
    bool                 signaled = false;
};

struct MaliIcdSemaphore {
    bool     is_timeline   = false;
    uint64_t counter_value = 0;
};

struct MaliIcdEvent {
    bool signaled = false;
};

struct MaliIcdPipelineCache {
    uint64_t             magic = 0x50434143484531ULL;
    std::vector<uint8_t> payload;
};

struct MaliIcdImage {
    uint32_t             width = 64, height = 64, depth = 1, mip_levels = 1, array_layers = 1, format = 37;
    uint32_t             row_pitch = 0;
    int                  dmabuf_fd = -1;
    uint64_t             bound_gpu_va = 0;
    uint64_t             byte_size = 16384;
    uint64_t             aot_image_handle = 0;
    bool                 has_uploaded_data = false;
    std::vector<uint8_t> stub_texture_backing;
};

struct MaliIcdImageView {
    MaliIcdImage* image = nullptr;
    uint32_t      format = 37;
};

struct MaliIcdSampler {
    uint32_t mag_filter     = 1; // VK_FILTER_LINEAR
    uint32_t min_filter     = 1; // VK_FILTER_LINEAR
    uint32_t mipmap_mode    = 1; // VK_SAMPLER_MIPMAP_MODE_LINEAR
    uint32_t address_mode_u = 0; // VK_SAMPLER_ADDRESS_MODE_REPEAT
    uint32_t address_mode_v = 0;
    uint32_t address_mode_w = 0;
    float    max_anisotropy = 1.0f;
    float    max_lod        = 15.0f;
    uint64_t aot_handle     = 0;
};

struct MaliIcdRenderPass {
    uint32_t attachment_count = 1;
    uint32_t color_load_op    = 0;
    uint32_t depth_load_op    = 0;
};

struct MaliIcdImage;

struct MaliIcdFramebuffer {
    uint32_t           width = 64, height = 64;
    MaliMfbdDescriptor hw_mfbd{};
    MaliIcdImage*      color_rt0_image = nullptr;
    MaliIcdImage*      depth_image = nullptr;
    std::vector<float> depth_buffer;
    bool               cleared_in_rp = false;
};

struct MaliIcdQueryPool {
    uint32_t              query_count = 8;
    std::vector<uint64_t> results;
};

struct MaliIcdDescriptorSet {
    uint64_t          bound_buffer_va[64]{};
    uint64_t          bound_buffer_range[64]{};
    uint64_t          bound_buffer_handle[64]{};
    uint64_t          bound_buffer_offset[64]{};
    MaliIcdImageView* bound_image_view[64]{};
    MaliIcdSampler*   bound_sampler[64]{};
};

struct MaliIcdRecordedCmd {
    enum Type {
        CMD_DISPATCH = 0,
        CMD_DRAW = 1,
        CMD_DRAW_INDEXED = 2,
        CMD_COPY_BUFFER = 3,
        CMD_COPY_BUFFER_TO_IMAGE = 4,
        CMD_BLIT_IMAGE = 5,
        CMD_CLEAR_COLOR_IMAGE = 6,
        CMD_CLEAR_ATTACHMENTS = 7,
        CMD_WRITE_TIMESTAMP = 8,
        CMD_PIPELINE_BARRIER = 9,
        CMD_SET_EVENT = 10,
        CMD_RESET_EVENT = 11,
        CMD_WAIT_EVENTS = 12
    } type;
    uint32_t              rp_draw_idx = 0;
    MaliIcdPipeline*      pipeline = nullptr;
    MaliIcdDescriptorSet* desc_set = nullptr;
    MaliIcdFramebuffer*   framebuffer = nullptr;
    uint32_t              dynamic_offset = 0;
    uint32_t              wg_x = 1, wg_y = 1, wg_z = 1;
    uint32_t              index_count = 0, instance_count = 1;
    uint32_t              first_vertex = 0;
    uint32_t              first_index = 0;
    int32_t               vertex_offset = 0;
    uint32_t              first_instance = 0;
    uint64_t              vertex_bo_va = 0;
    uint64_t              vertex_bo_size = 0;
    uint64_t              vertex_bo_vas[8]{};
    uint64_t              vertex_bo_sizes[8]{};
    uint64_t              index_bo_va = 0;
    uint64_t              index_bo_size = 0;
    uint32_t              index_type = 1; // 0 = UINT16, 1 = UINT32
    uint8_t               push_constants[256]{};
    uint64_t              src_va = 0, dst_va = 0, copy_bytes = 0;
    MaliIcdImage*         src_image = nullptr;
    MaliIcdImage*         dst_image = nullptr;
    uint32_t              clear_rgba8 = 0xFF000000U;
    MaliIcdQueryPool*     query_pool = nullptr;
    uint32_t              query_index = 0;
    uint64_t              event_handle = 0;
    std::vector<uint64_t> wait_events;
    uint32_t              src_stage_mask = 0;
    uint32_t              dst_stage_mask = 0;
};

struct MaliIcdCommandBuffer {
    uintptr_t                        loader_magic = ICD_LOADER_MAGIC;
    uint64_t                         sidecar_tag = MALI_SIDECAR_TAG_CMDBUF;
    void*                            native_cmdbuf = nullptr;
    MaliIcdDevice*                   device = nullptr;
    std::vector<uint8_t>             aot_cmdbuf_mem;
    MaliIcdPipeline*                 current_pipeline = nullptr;
    MaliIcdDescriptorSet*            current_desc_set = nullptr;
    MaliIcdDescriptorSet*            bound_desc_sets[4]{};
    MaliIcdFramebuffer*              active_fb = nullptr;
    std::unique_ptr<MaliIcdFramebuffer> dynamic_rendering_fb;
    uint64_t                         bound_vertex_bo_va = 0;
    uint64_t                         bound_vertex_bo_size = 0;
    uint64_t                         bound_vertex_bo_vas[8]{};
    uint64_t                         bound_vertex_bo_sizes[8]{};
    uint64_t                         bound_index_bo_va  = 0;
    uint64_t                         bound_index_bo_size = 0;
    uint32_t                         bound_index_type   = 1;
    uint32_t                         dynamic_ubo_offset = 0;
    uint8_t                          push_constants[256]{};
    float                            blend_constants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float                            line_width         = 1.0f;
    float                            depth_bias_const   = 0.0f;
    float                            depth_bias_clamp   = 0.0f;
    float                            depth_bias_slope   = 0.0f;
    float                            min_depth_bounds   = 0.0f;
    float                            max_depth_bounds   = 1.0f;
    uint32_t                         stencil_comp_mask  = 0xFFFFFFFFU;
    uint32_t                         stencil_write_mask = 0xFFFFFFFFU;
    uint32_t                         stencil_ref        = 0;
    bool                             conditional_active = true;
    uint32_t                         rp_draw_counter    = 0;
    std::vector<MaliIcdRecordedCmd>  cmds;
};

static inline MaliIcdCommandBuffer* icdGetCommandBuffer(const void* handle) {
    if (!handle) return nullptr;
    if (auto* s = icdGetSidecar<MaliIcdCommandBuffer>(handle, MALI_SIDECAR_TAG_CMDBUF)) {
        return s;
    }
    const auto* raw = static_cast<const MaliIcdCommandBuffer*>(handle);
    if (raw->loader_magic == ICD_LOADER_MAGIC && raw->sidecar_tag == MALI_SIDECAR_TAG_CMDBUF) {
        return const_cast<MaliIcdCommandBuffer*>(raw);
    }
    return nullptr;
}

static inline void* resolveAotHandle(void* handle) {
    if (!handle) return nullptr;
    if (icdHasSidecarSlot(handle)) return handle;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(handle);
    if (addr < 0x10000ULL || (addr & 0x7ULL) != 0ULL) return handle;
    const auto* words = static_cast<const uint64_t*>(handle);
    // Note: libvulkan.so.1 overwrites words[0] (VK_LOADER_DATA) with its dispatch table pointer,
    // so identify MaliIcd* wrapper structs by their 64-bit sidecar_tag in words[1].
    switch (words[1]) {
        case MALI_SIDECAR_TAG_INSTANCE: {
            const auto* s = static_cast<const MaliIcdInstance*>(handle);
            return s->native_instance ? s->native_instance : handle;
        }
        case MALI_SIDECAR_TAG_PHYSDEV: {
            const auto* s = static_cast<const MaliIcdPhysicalDevice*>(handle);
            return s->native_phys_dev ? s->native_phys_dev : handle;
        }
        case MALI_SIDECAR_TAG_DEVICE: {
            const auto* s = static_cast<const MaliIcdDevice*>(handle);
            return s->native_device ? s->native_device : handle;
        }
        case MALI_SIDECAR_TAG_QUEUE: {
            const auto* s = static_cast<const MaliIcdQueue*>(handle);
            return s->native_queue ? s->native_queue : handle;
        }
        case MALI_SIDECAR_TAG_CMDBUF: {
            const auto* s = static_cast<const MaliIcdCommandBuffer*>(handle);
            return s->native_cmdbuf ? s->native_cmdbuf : handle;
        }
        default:
            return handle;
    }
}

// ============================================================================
// Global ICD Resource Tracking (Buffers & Images)
// ============================================================================
struct IcdBufferRecord {
    uint64_t bound_gpu_va = 0;
    uint64_t size         = 0;
};

struct IcdImageRecord {
    uint64_t bound_gpu_va = 0;
    uint32_t width        = 0;
    uint32_t height       = 0;
};

static inline bool is_probable_icd_ptr(uint64_t ptr) {
    return (ptr >= 0x10000ULL && ptr <= 0x00007fffffffffffULL && (ptr & 0x7ULL) == 0);
}

struct IcdBufferMap : public std::unordered_map<uint64_t, IcdBufferRecord> {
    iterator find(uint64_t handle) {
        auto it = std::unordered_map<uint64_t, IcdBufferRecord>::find(handle);
        if (it != end()) return it;
        if (is_probable_icd_ptr(handle)) {
            const auto* buf = reinterpret_cast<const MaliIcdBuffer*>(handle);
            (*this)[handle] = {buf->bound_gpu_va, buf->size_bytes ? buf->size_bytes : buf->size};
            return std::unordered_map<uint64_t, IcdBufferRecord>::find(handle);
        }
        return end();
    }
    const_iterator find(uint64_t handle) const {
        return std::unordered_map<uint64_t, IcdBufferRecord>::find(handle);
    }
};

struct IcdImageMap : public std::unordered_map<uint64_t, IcdImageRecord> {
    iterator find(uint64_t handle) {
        auto it = std::unordered_map<uint64_t, IcdImageRecord>::find(handle);
        if (it != end()) return it;
        if (is_probable_icd_ptr(handle)) {
            const auto* img = reinterpret_cast<const MaliIcdImage*>(handle);
            (*this)[handle] = {img->bound_gpu_va, img->width, img->height};
            return std::unordered_map<uint64_t, IcdImageRecord>::find(handle);
        }
        return end();
    }
    const_iterator find(uint64_t handle) const {
        return std::unordered_map<uint64_t, IcdImageRecord>::find(handle);
    }
};

extern std::mutex   g_icd_mutex;
extern IcdBufferMap g_buffers;
extern IcdImageMap  g_images;

uint64_t icdAllocKbaseBo(MaliIcdDevice* dev, uint64_t pages, uint64_t flags);
