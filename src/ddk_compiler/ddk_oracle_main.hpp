// Shared CLI entrypoint and architecture hooks for Valhall and Bifrost DDK
// shader compiler oracles (unifies panthor_r54p3_oracle.cpp and bifrost_oracle.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

struct cmpbe_chunk_CMMN;

namespace mali_bionic::oracle {

struct OracleArchHooks {
    const char *arch_name = "Valhall";
    const char *core_help = "GPU core: Mali-G615 (default), Mali-G715, Immortalis-G720";
    uint32_t (*core_name_to_gpu_id)(const std::string &core) = nullptr;
    void (*disassemble_shader)(FILE *fp, const void *code, size_t size,
                               bool verbose, const cmpbe_chunk_CMMN *ctx) = nullptr;
};

int run_ddk_oracle_main(int argc, char **argv, const OracleArchHooks &hooks);

} // namespace mali_bionic::oracle
