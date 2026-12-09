#include "ddk_oracle_main.hpp"
#include "bifrost_disasm.h"

namespace {

uint32_t bifrost_core_name_to_gpu_id(const std::string &core) {
    if (core == "Mali-G76" || core == "g76") return 0x120100;
    if (core == "Mali-G52" || core == "g52") return 0x120100;
    if (core == "Mali-G72" || core == "g72") return 0x0e0001;
    if (core == "Mali-G51" || core == "g51") return 0x070900;
    if (core == "Mali-G31" || core == "g31") return 0x070930;
    if (core == "Mali-G71" || core == "g71") return 0x060000;
    return 0x120100;
}

void disassemble_bifrost_hook(FILE *fp, const void *code, size_t size,
                              bool /*verbose*/, const cmpbe_chunk_CMMN *ctx) {
    (void)bifrost_disassemble_shader(fp, static_cast<const uint8_t *>(code), size, ctx, nullptr);
}

} // namespace

int main(int argc, char **argv) {
    mali_bionic::oracle::OracleArchHooks hooks{};
    hooks.arch_name = "Bifrost";
    hooks.core_help = "Bifrost JM GPU core: Mali-G76/G52 (default), Mali-G72, Mali-G51, Mali-G31, Mali-G71";
    hooks.core_name_to_gpu_id = &bifrost_core_name_to_gpu_id;
    hooks.disassemble_shader = &disassemble_bifrost_hook;
    return mali_bionic::oracle::run_ddk_oracle_main(argc, argv, hooks);
}
