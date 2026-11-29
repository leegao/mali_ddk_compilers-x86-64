#!/usr/bin/env bash
set -euo pipefail

# Regenerates all auto-generated files under oracle_runtime/generated/ and
# bionic2llvm/aarch64/abi_aapcs64.hpp.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${ROOT_DIR}"

echo "[1/5] Generating bionic2llvm/aarch64/abi_aapcs64.hpp..."
python3 bionic2llvm/aarch64/gen_aapcs64.py

echo "[2/5] Generating oracle_runtime/generated/r54p3_debug_symbols.h..."
python3 scripts/extract_r54p3_debug_symbols.py --so "${MALI_SO:-ddk/libGLES_mali.so}"

echo "[3/5] Generating oracle_runtime/generated/mali_bionic_stubs_autogen.h & mali_plt_thunks_autogen.{h,cpp}..."
python3 scripts/gen_bionic_glibc_stubs.py

echo "[4/5] Generating oracle_runtime/generated/mali_vk_dispatch_table_autogen.h..."
python3 scripts/gen_aapcs64_vk_thunks.py

if [ -n "${VK_XML:-}" ] && [ -f "${VK_XML}" ]; then
    echo "[5/5] Generating oracle_runtime/generated/mali_aot_forwarders_autogen.{h,cpp} from ${VK_XML}..."
    python3 scripts/gen_r54p3_physdev_wrappers.py --vk-xml "${VK_XML}"
elif [ -f "specs/vk.xml" ] || [ -f "/usr/share/vulkan/registry/vk.xml" ]; then
    echo "[5/5] Generating oracle_runtime/generated/mali_aot_forwarders_autogen.{h,cpp}..."
    python3 scripts/gen_r54p3_physdev_wrappers.py
else
    echo "[5/5] Skipping mali_aot_forwarders_autogen.{h,cpp} (set VK_XML=/path/to/vk.xml to regenerate)."
fi
python3 "$(dirname "$0")/gen_cmpbe_chunks.py"
