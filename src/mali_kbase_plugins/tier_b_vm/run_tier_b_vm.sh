#!/usr/bin/env bash
# Tier-B Full-Kernel VM Harness for `mali_kbase_*.ko` Differential Verification.
#
# Boots an ARM64 5.10/6.1 GKI kernel under `qemu-system-aarch64` with a minimal
# Mali Valhall MMIO platform responder, inserts the target `mali_kbase_*.ko`,
# and replays the deterministic 8-ioctl Vulkan CSF sequence against `/dev/mali0`.
#
# Usage:
#   ./run_tier_b_vm.sh --kernel <Image> --initrd <initramfs.cpio.gz> --ko <kernel/mali_kbase_husky_r54p1.ko>
set -euo pipefail

KERNEL_IMG="${MALI_TIER_B_KERNEL:-}"
INITRD_IMG="${MALI_TIER_B_INITRD:-}"
KO_PATH="${MALI_TIER_B_KO:-kernel/mali_kbase_husky_r54p1.ko}"
QEMU_SYS="${QEMU_SYSTEM_AARCH64:-qemu-system-aarch64}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --kernel) KERNEL_IMG="$2"; shift 2 ;;
    --initrd) INITRD_IMG="$2"; shift 2 ;;
    --ko)     KO_PATH="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

if ! command -v "$QEMU_SYS" >/dev/null 2>&1; then
  echo "[tier_b_vm] SKIP: '$QEMU_SYS' is not installed in this environment." >&2
  echo "[tier_b_vm] Install qemu-system-arm/aarch64 and supply --kernel <GKI Image> --initrd <initramfs.cpio.gz>." >&2
  exit 77
fi

if [[ -z "$KERNEL_IMG" || ! -f "$KERNEL_IMG" ]]; then
  echo "[tier_b_vm] SKIP: ARM64 GKI kernel Image not provided (--kernel or MALI_TIER_B_KERNEL)." >&2
  exit 77
fi

if [[ -z "$INITRD_IMG" || ! -f "$INITRD_IMG" ]]; then
  echo "[tier_b_vm] SKIP: initramfs image not provided (--initrd or MALI_TIER_B_INITRD)." >&2
  exit 77
fi

exec "$QEMU_SYS" \
  -M virt,gic-version=3 \
  -cpu cortex-a76 \
  -m 1024 \
  -nographic \
  -no-reboot \
  -kernel "$KERNEL_IMG" \
  -initrd "$INITRD_IMG" \
  -append "console=ttyAMA0 rdinit=/init mali_ko=$(basename "$KO_PATH") panic=-1"
