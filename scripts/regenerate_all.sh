#!/usr/bin/env bash
set -euo pipefail

# Regenerates all auto-generated files under src/ddk_compiler/generated/
# (and src/ddk_compiler/cmpbe_chunks.h).
#
# Usage:
#   scripts/regenerate_all.sh          # regenerate all tracked outputs in-place
#   scripts/regenerate_all.sh --check  # verify tracked outputs match generators (zero drift)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${ROOT_DIR}"

CHECK_MODE=0
for arg in "$@"; do
    case "${arg}" in
        --check) CHECK_MODE=1 ;;
        -h|--help)
            echo "Usage: $0 [--check]"
            exit 0
            ;;
        *)
            echo "Unknown argument: ${arg}" >&2
            exit 2
            ;;
    esac
done

TRACKED_GEN_FILES=(
    "src/ddk_compiler/generated/mali_bionic_stubs_autogen.h"
    "src/ddk_compiler/generated/mali_plt_thunks_autogen.h"
    "src/ddk_compiler/generated/mali_plt_thunks_autogen.cpp"
    "src/ddk_compiler/generated/mali_vk_dispatch_table_autogen.h"
    "src/ddk_compiler/cmpbe_chunks.h"
)

if [ "${CHECK_MODE}" -eq 1 ]; then
    # Non-mutating drift check: emit all outputs into an isolated temp directory
    # so concurrent ctest -j / builds never observe in-place writes.
    TMP_OUT="$(mktemp -d)"
    trap 'rm -rf "${TMP_OUT}"' EXIT
    mkdir -p "${TMP_OUT}/src/ddk_compiler/generated"

    python3 scripts/gen_bionic_glibc_stubs.py --out-dir "${TMP_OUT}/src/ddk_compiler/generated" >/dev/null
    python3 scripts/gen_aapcs64_vk_thunks.py --out-dir "${TMP_OUT}/src/ddk_compiler/generated" >/dev/null
    python3 "${SCRIPT_DIR}/gen_cmpbe_chunks.py" --check >/dev/null

    DRIFT=0
    for f in         "src/ddk_compiler/generated/mali_bionic_stubs_autogen.h"         "src/ddk_compiler/generated/mali_plt_thunks_autogen.h"         "src/ddk_compiler/generated/mali_plt_thunks_autogen.cpp"         "src/ddk_compiler/generated/mali_vk_dispatch_table_autogen.h"; do
        if [ ! -f "${TMP_OUT}/${f}" ] || ! cmp -s "${ROOT_DIR}/${f}" "${TMP_OUT}/${f}"; then
            echo "[DRIFT] ${f} differs from generator output! Run scripts/regenerate_all.sh." >&2
            diff -u "${ROOT_DIR}/${f}" "${TMP_OUT}/${f}" | head -n 40 >&2 || true
            DRIFT=1
        fi
    done
    if [ "${DRIFT}" -ne 0 ]; then
        exit 1
    fi
    echo "[OK] All tracked generated files match scripts/regenerate_all.sh (0 drift, non-mutating)."
    exit 0
fi

echo "[1/5] Generating src/ddk_metadata/generated/r54p3_debug_symbols.h..."
python3 scripts/extract_r54p3_debug_symbols.py --so "${MALI_SO:-ddk/libGLES_mali.so}"

echo "[2/5] Generating src/ddk_compiler/generated/mali_bionic_stubs_autogen.h & mali_plt_thunks_autogen.{h,cpp}..."
python3 scripts/gen_bionic_glibc_stubs.py

echo "[3/5] Generating src/ddk_compiler/generated/mali_vk_dispatch_table_autogen.h..."
python3 scripts/gen_aapcs64_vk_thunks.py

if [ -n "${VK_XML:-}" ] && [ -f "${VK_XML}" ]; then
    echo "[4/5] Generating src/ddk_compiler/generated/mali_aot_forwarders_autogen.{h,cpp} from ${VK_XML}..."
    python3 scripts/gen_r54p3_physdev_wrappers.py --vk-xml "${VK_XML}"
elif [ -f "specs/vk.xml" ] || [ -f "/usr/share/vulkan/registry/vk.xml" ]; then
    echo "[4/5] Generating src/ddk_compiler/generated/mali_aot_forwarders_autogen.{h,cpp}..."
    python3 scripts/gen_r54p3_physdev_wrappers.py
else
    echo "[4/5] Skipping mali_aot_forwarders_autogen.{h,cpp} (set VK_XML=/path/to/vk.xml to regenerate)."
fi

echo "[5/5] Generating src/ddk_compiler/cmpbe_chunks.h..."
python3 "${SCRIPT_DIR}/gen_cmpbe_chunks.py"
