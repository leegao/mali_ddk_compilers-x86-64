#pragma once

#include "pass_hook_policy.hpp"

#include <cstdint>
#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <vector>

struct AOTCPUState;
struct cmpbe_chunk_MBS2;

namespace mali_bionic::r54p3 {

struct GuestRawOStream {
    const uint64_t* vtable;   // +0x00
    uint32_t pad0;            // +0x08
    uint32_t pad1;            // +0x0c
    char* out_buf_start;      // +0x10
    char* out_buf_end;        // +0x18
    char* out_buf_cur;        // +0x20
    uint64_t color_enabled;   // +0x28
    void* tied_stream;        // +0x30
    uint32_t buffer_mode;     // +0x38 (0 = Unbuffered)
    uint32_t pad2;            // +0x3c
    std::string* dest;        // +0x40
};


std::string dump_guest_module(AOTCPUState* cpu, const void* mod);
std::string dump_guest_function(AOTCPUState* cpu, const void* fn);
std::string dump_guest_machine_function(AOTCPUState* cpu, const void* mf);
void summarize_llvm_ir(const std::string& ir, int& out_bbs, int& out_insts, std::string& out_hist);
void summarize_mir(const std::string& mir, int& out_mbbs, int& out_mis, std::string& out_hist);
void sample_lir_counts_fast(const PassHookSlot& slot, const void* ctx, uint32_t& out_bbs, uint32_t& out_nodes);
void emit_lir_stats(const PassHookState& st, const PassHookSlot& slot, const void* ctx);
void write_json_str(std::ostringstream& os, const std::string& s);

} // namespace mali_bionic::r54p3
