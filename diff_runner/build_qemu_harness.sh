#!/usr/bin/env bash
set -euo pipefail

# Builds the freestanding AArch64 qemu_unit_harness binary using clang+lld
# (including the clang inside llvm-mingw) or aarch64-linux-gnu-gcc.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_BIN="${1:-${SCRIPT_DIR}/build/qemu_unit_harness}"
mkdir -p "$(dirname "${OUT_BIN}")"

if [ -n "${CLANG_AARCH64:-}" ] && [ -x "${CLANG_AARCH64}" ]; then
    "${CLANG_AARCH64}" --target=aarch64-linux-gnu -O2 -ffreestanding -nostdlib -static -fuse-ld=lld \
        "${SCRIPT_DIR}/qemu_unit_harness.c" -o "${OUT_BIN}"
    echo "Built ${OUT_BIN} with ${CLANG_AARCH64}"
    exit 0
fi

if command -v clang >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1; then
    clang --target=aarch64-linux-gnu -O2 -ffreestanding -nostdlib -static -fuse-ld=lld \
        "${SCRIPT_DIR}/qemu_unit_harness.c" -o "${OUT_BIN}"
    echo "Built ${OUT_BIN} with clang + ld.lld"
    exit 0
fi

if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    aarch64-linux-gnu-gcc -O2 -ffreestanding -nostdlib -static \
        "${SCRIPT_DIR}/qemu_unit_harness.c" -o "${OUT_BIN}"
    echo "Built ${OUT_BIN} with aarch64-linux-gnu-gcc"
    exit 0
fi

echo "Error: set CLANG_AARCH64=/path/to/clang (with ld.lld) or install aarch64-linux-gnu-gcc." >&2
exit 1
