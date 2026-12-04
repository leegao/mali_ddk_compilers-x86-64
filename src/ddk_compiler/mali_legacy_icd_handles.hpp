#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
enum MaliGpuProfileId : uint32_t {
    MALI_PROFILE_G76_JM   = 0x7212U,
    MALI_PROFILE_G78_JM   = 0x9091U,
    MALI_PROFILE_G615_CSF = 0xB883U,
    MALI_PROFILE_G720_CSF = 0xC880U,
    MALI_PROFILE_G925_CSF = 0xD880U,
};

struct MaliMfbdDescriptor {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t sample_count;
    uint32_t clear_color_rgba8;
    float    clear_depth;
    uint64_t color_rt0_gpu_va;
    uint64_t depth_bo_gpu_va;
    uint64_t tiler_heap_gpu_va;
    uint64_t stats_bo_gpu_va;
};

// Quarantined legacy Vulkan ICD handle wrappers still referenced by
// generated/mali_aot_forwarders_autogen.cpp and mali_compiler_runtime_core.cpp.

#include "mali_icd_sidecar.hpp"

const VkAllocationCallbacks* icdGetSidecarAllocator(const VkAllocationCallbacks* upstream);

// Dispatchable ICD Handles (MUST start with uintptr_t loader_magic = 0x01CDC0DE)
struct MaliIcdPhysicalDevice {
    uintptr_t loader_magic = ICD_LOADER_MAGIC;
    uint64_t  sidecar_tag = MALI_SIDECAR_TAG_PHYSDEV;
    void*     native_phys_dev = nullptr;
    void*     parent_instance = nullptr;
    uint8_t   aot_internal[2048]{};
    uint8_t   aot_inst_internal[512]{};
    bool      aot_layout_initialized = false;

    void* getAotHandle();
    void initAotInternalLayout();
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

struct MaliIcdDeviceMemory {
    uint64_t gpu_va     = 0;
    uint64_t size_bytes = 0;
    uint64_t pages      = 0;
    int      dmabuf_fd  = -1;
};

struct MaliIcdBuffer {
    uint64_t hdr_meta     = 9;
    uint64_t dev_plus_8   = 0;
    uint64_t usage        = 0;
    uint32_t create_flags = 0;
    uint32_t ext_handles  = 0;
    uint64_t bound_gpu_va = 0;
    uint64_t size_bytes   = 0;
    uint8_t  is_sparse    = 0;
    uint8_t  pad31[7]{};
    uint64_t size         = 0;
    uint64_t reserved40   = 0;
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
    uint32_t              execution_model          = 0;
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
    uint32_t                       topology       = 3;
    uint32_t                       cull_mode      = 0;
    uint32_t                       front_face     = 0;
    uint32_t                       polygon_mode   = 0;
    bool                           depth_test     = true;
    bool                           depth_write    = true;
    uint32_t                       depth_compare  = 1;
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
    uint32_t mag_filter     = 1;
    uint32_t min_filter     = 1;
    uint32_t mipmap_mode    = 1;
    uint32_t address_mode_u = 0;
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
};

MaliIcdInstance* icdGetInstance(const void* handle);
MaliIcdPhysicalDevice* icdGetPhysicalDevice(const void* handle);
MaliIcdDevice* icdGetDevice(const void* handle);
MaliIcdQueue* icdGetQueue(const void* handle);
MaliIcdCommandBuffer* icdGetCommandBuffer(const void* handle);
void* resolveAotHandle(void* handle);

extern std::mutex g_icd_mutex;

uint64_t icdAllocKbaseBo(MaliIcdDevice* dev, uint64_t pages, uint64_t flags);
