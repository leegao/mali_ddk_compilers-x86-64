#include "ddk_oracle_main.hpp"

extern "C" void disassemble_valhall(FILE *fp, const void *code, size_t size,
                                    bool verbose, const cmpbe_chunk_CMMN *ctx);

namespace {

uint32_t valhall_core_name_to_gpu_id(const std::string &core) {
    if (core == "Mali-G720" || core == "Immortalis-G720" || core == "g720") return 0x1d0000;
    if (core == "Mali-G77"  || core == "g77")  return 0x110001;
    if (core == "Mali-G78"  || core == "g78")  return 0x120000;
    if (core == "Mali-G57"  || core == "g57")  return 0x100000;
    if (core == "Mali-G710" || core == "g710") return 0x150000;
    if (core == "Mali-G715" || core == "Immortalis-G715" || core == "g715") return 0x1c0000;
    if (core == "Mali-G615" || core == "g615") return 0x1c0000;
    return 0x1c0000;
}

} // namespace

int main(int argc, char **argv) {
    mali_bionic::oracle::OracleArchHooks hooks{};
    hooks.arch_name = "Valhall";
    hooks.core_help = "GPU core: Mali-G615 (default), Mali-G715, Immortalis-G720";
    hooks.core_name_to_gpu_id = &valhall_core_name_to_gpu_id;
    hooks.disassemble_shader = &disassemble_valhall;
    return mali_bionic::oracle::run_ddk_oracle_main(argc, argv, hooks);
}
