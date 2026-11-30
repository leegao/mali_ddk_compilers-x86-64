#include "lifting/wrapper_emitter.h"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <vector>

namespace mali_bionic {

namespace {

using IRValue = ultrs::llvm_ir::Value;
using IROpTag = ultrs::llvm_ir::OpTag;
using IRBuilder = ultrs::llvm_ir::IRBuilder;
using IRFunction = ultrs::llvm_ir::Function;
using IRBasicBlock = ultrs::llvm_ir::BasicBlock;

std::string hex8(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%08llx", static_cast<unsigned long long>(v));
    return buf;
}

} // namespace

void emitAotWrapper(ultrs::llvm_ir::Module &M,
                    const LifterConfig &cfg,
                    const std::set<uint64_t> &func_set,
                    const std::string &wname,
                    uint64_t rva) {
    IRFunction *fn = M.create_function("aot_" + wname, rva, rva + 4);
    IRBasicBlock *bb = fn->create_block("entry", rva);
    IRBuilder wb(fn, bb);
    if (func_set.count(rva)) {
        wb.CreateDirectCall("aot_sub_" + hex8(rva), rva, rva);
    } else {
        wb.CreateVoidCall("mali_jit_dispatch",
                          {IRValue::cpu_ptr(), IRValue::imm_u64(cfg.image_base + rva)},
                          IROpTag::IndirectCall);
    }
    wb.CreateRetVoid(rva);
}

void buildWrappersAndRuntime(ultrs::llvm_ir::Module &M,
                             const ELF64LoaderAndCallGraphPass &loader,
                             const LifterConfig &cfg,
                             const std::set<uint64_t> &func_set) {
    // @<prefix>_get_init_array_count() -> i64
    M.extra_raw_functions.push_back(
        "define i64 @" + cfg.prefix + "_get_init_array_count() nounwind {\n"
        "  ret i64 " + std::to_string(loader.init_array_funcs.size()) + "\n"
        "}");

    // @<prefix>_get_init_array_entry(i64 %idx) -> i64
    {
        std::ostringstream fn_ss;
        fn_ss << "define i64 @" << cfg.prefix << "_get_init_array_entry(i64 %idx) nounwind {\nentry:\n"
              << "  switch i64 %idx, label %def [ ";
        for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
            fn_ss << "i64 " << i << ", label %e" << i << " ";
        }
        fn_ss << "]\ndef:\n  ret i64 0\n";
        for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
            fn_ss << "e" << i << ":\n  ret i64 " << (cfg.image_base + loader.init_array_funcs[i]) << "\n";
        }
        fn_ss << "}";
        M.extra_raw_functions.push_back(fn_ss.str());
    }

    // @<prefix>_run_dt_init_array_entry(ptr %c, i64 %idx)
    {
        std::ostringstream fn_ss;
        fn_ss << "define void @" << cfg.prefix << "_run_dt_init_array_entry(ptr %c, i64 %idx) nounwind {\nentry:\n"
              << "  switch i64 %idx, label %done [ ";
        for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
            if (func_set.count(loader.init_array_funcs[i])) {
                fn_ss << "i64 " << i << ", label %init_" << i << " ";
            }
        }
        fn_ss << "]\n";
        for (size_t i = 0; i < loader.init_array_funcs.size(); ++i) {
            uint64_t rva = loader.init_array_funcs[i];
            if (func_set.count(rva)) {
                fn_ss << "init_" << i << ":\n  call void @" << cfg.prefix << "_sub_" << hex8(rva) << "(ptr %c)\n  ret void\n";
            }
        }
        fn_ss << "done:\n  ret void\n}";
        M.extra_raw_functions.push_back(fn_ss.str());
    }

    // @<prefix>_run_dt_init_array(ptr %c) via IRBuilder
    {
        IRFunction *fn = M.create_function(cfg.prefix + "_run_dt_init_array", 0, 0);
        IRBasicBlock *bb = fn->create_block("entry", 0);
        IRBuilder wb(fn, bb);
        for (uint64_t rva : loader.init_array_funcs) {
            if (func_set.count(rva)) {
                wb.CreateDirectCall(cfg.prefix + "_sub_" + hex8(rva), 0, rva);
            }
        }
        wb.CreateRetVoid(0);
    }

    if (!cfg.is_libcpp) {
        std::set<std::string> emitted_aot_wrappers;
        for (const auto &vk_ent : loader.vk_dispatch_entries) {
            uint64_t rva = loader.findFuncStart(vk_ent.second);
            if (rva == 0) rva = vk_ent.second;
            if (emitted_aot_wrappers.insert(vk_ent.first).second) {
                emitAotWrapper(M, cfg, func_set, vk_ent.first, rva);
            }
        }
        for (const char *sym : {
                 "cmpbe_v2_deserialize_MBS2_to_C", "cmpbe_v2_init_options", "cmpbe_v2_set_option_value",
                 "cmpbe_v2_free_compilation_result", "cmpbe_v2_compile_multiple_shaders",
                 "cmpbe_v2_compile_single_shader", "cmpbe_blend_shadergen_generate_shader",
                 "cmpbep_v2_get_variant_info", "cmpbe_has_robustness", "cmpbep_shutdown_llvm",
                 "vk_hal_open", "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
                 "vkEnumerateInstanceVersion", "vkEnumerateInstanceLayerProperties",
                 "vkEnumerateInstanceExtensionProperties", "vkEnumeratePhysicalDevices",
                 "vkEnumeratePhysicalDeviceGroups", "vkGetPhysicalDeviceProperties",
                 "vkGetPhysicalDeviceFeatures", "vkGetPhysicalDeviceFeatures2",
                 "vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceMemoryProperties2",
                 "vkGetPhysicalDeviceQueueFamilyProperties", "vkGetPhysicalDeviceQueueFamilyProperties2",
                 "vkEnumerateDeviceExtensionProperties", "vkEnumerateDeviceLayerProperties",
                 "vkGetDeviceQueue", "vkGetDeviceQueue2", "vkGetBufferMemoryRequirements",
                 "vkGetBufferMemoryRequirements2", "vkGetBufferDeviceAddress",
                 "vkGetImageMemoryRequirements", "vkGetImageMemoryRequirements2",
                 "vkMapMemory", "vkUnmapMemory", "vkResetFences", "vkDestroyFence",
                 "vkDestroyDescriptorSetLayout", "vkDestroyPipelineLayout",
                 "vkCreateShaderModule", "vkDestroyShaderModule",
                 "vkCmdSetBlendConstants", "vkCmdSetDepthBias", "vkCmdSetDepthBounds",
                 "vkCmdSetLineWidth", "vkCmdSetStencilCompareMask", "vkCmdSetStencilReference",
                 "vkCmdSetStencilWriteMask", "mali_gpu_props_get",
                 "kbase_version_check_csf", "kbase_version_check_jm", "kbase_version_check_reserved",
                 "kbase_set_flags", "kbase_job_submit", "kbase_post_term", "kbase_soft_event_update",
                 "kbase_mem_jit_init", "kbase_mem_exec_init", "kbase_mem_alloc", "kbase_mem_free",
                 "kbase_mem_query", "kbase_mem_commit", "kbase_mem_alias", "kbase_mem_import",
                 "kbase_mem_flags_change", "kbase_mem_sync", "kbase_cs_get_glb_iface",
                 "kbase_cs_queue_register", "kbase_cs_queue_register_ex", "kbase_cs_queue_terminate",
                 "kbase_cs_queue_bind", "kbase_cs_queue_kick", "kbase_cs_queue_group_create",
                 "kbase_cs_queue_group_terminate", "kbase_cs_tiler_heap_init", "kbase_cs_tiler_heap_term",
                 "kbase_kcpu_queue_create", "kbase_kcpu_queue_delete", "kbase_kcpu_queue_enqueue",
             }) {
            if (loader.addr_by_name.count(sym) && !emitted_aot_wrappers.count(sym)) {
                uint64_t rva = loader.findFuncStart(loader.addr_by_name.at(sym));
                if (rva == 0) rva = loader.addr_by_name.at(sym);
                if (emitted_aot_wrappers.insert(sym).second) {
                    emitAotWrapper(M, cfg, func_set, sym, rva);
                }
            }
        }
    }

    // @<prefix>_indirect_dispatch(ptr %c, i64 %target_va)
    // Split into bounded-size switch parts so LLVM optimizes/codegens rapidly.
    {
        static constexpr size_t kDispatchPartSize = 1024;
        std::vector<uint64_t> sorted_funcs(loader.closure_funcs.begin(), loader.closure_funcs.end());
        std::sort(sorted_funcs.begin(), sorted_funcs.end());

        struct DispatchPart {
            size_t begin;
            size_t end;
            uint64_t lo;
            uint64_t hi;
        };
        std::vector<DispatchPart> parts;
        for (size_t i = 0; i < sorted_funcs.size(); i += kDispatchPartSize) {
            size_t j = std::min(i + kDispatchPartSize, sorted_funcs.size());
            parts.push_back({i, j, cfg.image_base + sorted_funcs[i], cfg.image_base + sorted_funcs[j - 1]});
        }

        for (size_t p = 0; p < parts.size(); ++p) {
            std::ostringstream fn_ss;
            fn_ss << "define void @" << cfg.prefix << "_indirect_dispatch_part_" << p
                  << "(ptr %c, i64 %target_va) noinline nounwind {\nentry:\n"
                  << "  switch i64 %target_va, label %fallback [ ";
            for (size_t i = parts[p].begin; i < parts[p].end; ++i) {
                uint64_t faddr = sorted_funcs[i];
                fn_ss << "i64 " << (cfg.image_base + faddr) << ", label %call_" << hex8(faddr) << " ";
            }
            fn_ss << "]\n";
            for (size_t i = parts[p].begin; i < parts[p].end; ++i) {
                uint64_t faddr = sorted_funcs[i];
                fn_ss << "call_" << hex8(faddr) << ":\n  call void @" << cfg.prefix << "_sub_" << hex8(faddr) << "(ptr %c)\n  ret void\n";
            }
            fn_ss << "fallback:\n  call void @" << (cfg.is_libcpp ? "aot_unhandled_plt" : "mali_jit_dispatch") << "(ptr %c, i64 %target_va)\n  ret void\n}";
            M.extra_raw_functions.push_back(fn_ss.str());
        }

        std::ostringstream fn_ss;
        fn_ss << "define void @" << cfg.prefix << "_indirect_dispatch(ptr %c, i64 %target_va) nounwind {\n"
              << "entry:\n"
              << "  %is_null = icmp eq i64 %target_va, 0\n"
              << "  br i1 %is_null, label %handle_null, label %check_malloc\n"
              << "handle_null:\n  ret void\n"
              << "check_malloc:\n"
              << "  %is_malloc = icmp eq i64 %target_va, " << HLE_MALLOC_MAGIC << "\n"
              << "  br i1 %is_malloc, label %handle_malloc, label %check_free\n"
              << "handle_malloc:\n  call void @llvm.mali.bionic.plt64.malloc(ptr %c)\n  ret void\n"
              << "check_free:\n"
              << "  %is_free = icmp eq i64 %target_va, " << HLE_FREE_MAGIC << "\n"
              << "  br i1 %is_free, label %handle_free, label %check_vk_alloc\n"
              << "handle_free:\n  call void @llvm.mali.bionic.plt64.free(ptr %c)\n  ret void\n"
              << "check_vk_alloc:\n"
              << "  %is_vk_alloc = icmp eq i64 %target_va, " << HLE_VK_ALLOC_MAGIC << "\n"
              << "  br i1 %is_vk_alloc, label %handle_vk_alloc, label %check_vk_free\n"
              << "handle_vk_alloc:\n"
              << "  %vk_x1_ptr = getelementptr inbounds i8, ptr %c, i64 8\n"
              << "  %vk_sz = load i64, ptr %vk_x1_ptr, align 8\n"
              << "  %vk_mem = call ptr @calloc(i64 %vk_sz, i64 1)\n"
              << "  %vk_mem_i = ptrtoint ptr %vk_mem to i64\n"
              << "  %vk_x0_ptr = getelementptr inbounds i8, ptr %c, i64 0\n"
              << "  store i64 %vk_mem_i, ptr %vk_x0_ptr, align 8\n  ret void\n"
              << "check_vk_free:\n"
              << "  %is_vk_free = icmp eq i64 %target_va, " << HLE_VK_FREE_MAGIC << "\n"
              << "  br i1 %is_vk_free, label %handle_vk_free, label %check_tlsdesc\n"
              << "handle_vk_free:\n"
              << "  %vkf_x1_ptr = getelementptr inbounds i8, ptr %c, i64 8\n"
              << "  %vkf_addr = load i64, ptr %vkf_x1_ptr, align 8\n"
              << "  %vkf_ptr = inttoptr i64 %vkf_addr to ptr\n"
              << "  call void @free(ptr %vkf_ptr)\n  ret void\n"
              << "check_tlsdesc:\n"
              << "  %is_tlsdesc = icmp eq i64 %target_va, " << HLE_TLSDESC_MAGIC << "\n"
              << "  br i1 %is_tlsdesc, label %handle_tlsdesc, label %dispatch_switch\n"
              << "handle_tlsdesc:\n"
              << "  %x0_ptr = getelementptr inbounds i8, ptr %c, i64 0\n"
              << "  %desc_addr = load i64, ptr %x0_ptr, align 8\n"
              << "  %tls_off = call i64 @llvm.mali.bionic.tlsdesc(i64 %desc_addr)\n"
              << "  store i64 %tls_off, ptr %x0_ptr, align 8\n  ret void\n"
              << "dispatch_switch:\n";
        for (size_t p = 0; p < parts.size(); ++p) {
            if (p != 0) fn_ss << "check_" << p << ":\n";
            fn_ss << "  %ge_" << p << " = icmp uge i64 %target_va, " << parts[p].lo << "\n"
                  << "  %le_" << p << " = icmp ule i64 %target_va, " << parts[p].hi << "\n"
                  << "  %in_" << p << " = and i1 %ge_" << p << ", %le_" << p << "\n"
                  << "  br i1 %in_" << p << ", label %call_part_" << p << ", label %check_" << (p + 1) << "\n";
        }
        if (parts.empty()) {
            fn_ss << "  br label %fallback\n";
        } else {
            fn_ss << "check_" << parts.size() << ":\n  br label %fallback\n";
        }
        for (size_t p = 0; p < parts.size(); ++p) {
            fn_ss << "call_part_" << p << ":\n  call void @" << cfg.prefix << "_indirect_dispatch_part_" << p
                  << "(ptr %c, i64 %target_va)\n  ret void\n";
        }
        fn_ss << "fallback:\n  call void @" << (cfg.is_libcpp ? "aot_unhandled_plt" : "mali_jit_dispatch") << "(ptr %c, i64 %target_va)\n  ret void\n}";
        M.extra_raw_functions.push_back(fn_ss.str());
    }
}

} // namespace mali_bionic
