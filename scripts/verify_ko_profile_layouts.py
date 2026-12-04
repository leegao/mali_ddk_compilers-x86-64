#!/usr/bin/env python3
"""Verify KbaseProfileLayout offsets in ko_profile_layout.hpp against lifted LLVM IR.

Cross-checks every declarative offset in src/ddk_vulkan_icd/test_stub/ko_profile_layout.hpp
directly against build/lifted_ko/lifted_mali_kbase_<profile>.ll so copy-paste or
cross-version ABI offset drift is caught immediately in CTest.
"""

import argparse
import os
import re
import sys

PROFILE_LL_MAP = {
    "husky_r54p1": "lifted_mali_kbase_husky_r54p1.ll",
    "mt6878_r44p1": "lifted_mali_kbase_mt6878_r44p1.ll",
    "gs201_r47p0_csf": "lifted_mali_kbase_gs201_r47p0_csf_5_10_198.ll",
}

PROFILE_PREFIX_MAP = {
    "husky_r54p1": "lifted_husky_r54p1",
    "mt6878_r44p1": "lifted_mt6878_r44p1",
    "gs201_r47p0_csf": "lifted_gs201_r47p0_csf_5_10_198",
}


def parse_profile_layouts(hpp_path: str) -> dict[str, dict[str, int]]:
    with open(hpp_path, "r", encoding="utf-8") as f:
        text = f.read()

    profiles: dict[str, dict[str, int]] = {}
    block_re = re.compile(
        r"inline constexpr KbaseProfileLayout\s+\w+\s*\{(.*?)\};", re.S
    )
    for m in block_re.finditer(text):
        body = m.group(1)
        name_m = re.search(r'/\*profile_name=\*/"([^"]+)"', body)
        if not name_m:
            continue
        pname = name_m.group(1)
        fields: dict[str, int] = {}
        for fm in re.finditer(r"/\*([a-z0-9_]+)=\*/(\d+)(?:ULL|UL|U)?", body):
            fields[fm.group(1)] = int(fm.group(2))
        profiles[pname] = fields
    return profiles


def extract_fn_constants(ll_text: str, fn_name: str) -> set[int]:
    m = re.search(
        rf"define\b[^@]*@{re.escape(fn_name)}\([^\n]*\n(.*?)\n\}}", ll_text, re.S
    )
    if not m:
        return set()
    body = m.group(1)
    consts: set[int] = set()
    for line in body.splitlines():
        s = line.strip()
        if "%ko_" in s or "%reg_sp" in s:
            continue
        for pat in (
            r"=\s*add i64 %[A-Za-z0-9_]+,\s*(\d+)",
            r"=\s*sub i64 %[A-Za-z0-9_]+,\s*(\d+)",
            r"=\s*zext i32 (\d+) to i64",
            r"=\s*mul i64 %[A-Za-z0-9_]+,\s*(\d+)",
        ):
            cm = re.search(pat, s)
            if cm:
                consts.add(int(cm.group(1)))
    return consts


def verify_profile(
    pname: str, fields: dict[str, int], ll_dir: str
) -> tuple[int, list[str]]:
    ll_path = os.path.join(ll_dir, PROFILE_LL_MAP[pname])
    if not os.path.isfile(ll_path):
        return 0, [f"[{pname}] missing lifted IR file: {ll_path}"]

    with open(ll_path, "r", encoding="utf-8") as f:
        ll_text = f.read()

    prefix = PROFILE_PREFIX_MAP[pname]
    fn_cache: dict[str, set[int]] = {}

    def fn_consts(suffix: str) -> set[int]:
        if suffix not in fn_cache:
            fn_cache[suffix] = extract_fn_constants(ll_text, f"{prefix}_{suffix}")
        return fn_cache[suffix]

    errors: list[str] = []
    checks = 0

    def expect_const(fn_suffix: str, label: str, expected: int) -> None:
        nonlocal checks
        checks += 1
        consts = fn_consts(fn_suffix)
        if expected not in consts:
            errors.append(
                f"[{pname}] {label}: expected constant {expected} (0x{expected:x}) "
                f"not found in {prefix}_{fn_suffix}"
            )

    # 1. kbase_check_alloc_sizes: kctx->kbdev and kbdev->gpu_props.mmu.va_bits
    expect_const("kbase_check_alloc_sizes", "kctx_kbdev_off", fields["kctx_kbdev_off"])
    va_primary = fields["kbdev_gpu_va_bits_off"]
    va_alt = fields["kbdev_gpu_va_bits_alt_off"]
    checks += 1
    alloc_sz_consts = fn_consts("kbase_check_alloc_sizes")
    if va_primary not in alloc_sz_consts and va_alt not in alloc_sz_consts:
        errors.append(
            f"[{pname}] kbdev_gpu_va_bits_off: neither {va_primary} nor {va_alt} "
            f"found in {prefix}_kbase_check_alloc_sizes"
        )

    # 2. kbase_csf_queue_group_create: global_iface, group_num, groups_ptr, stream_num, csf.lock
    glb_off = fields["kbdev_csf_global_iface_off"]
    expect_const("kbase_csf_queue_group_create", "kbdev_csf_global_iface_off", glb_off)
    expect_const("kbase_csf_queue_group_create", "kctx_csf_lock_off", fields["kctx_csf_lock_off"])
    if pname == "husky_r54p1":
        expect_const(
            "kbase_csf_queue_group_create",
            "kbdev_gpu_id_arch_major_off",
            fields["kbdev_gpu_id_arch_major_off"],
        )
        expect_const(
            "kbase_csf_queue_group_create",
            "kbdev_neural_support_off",
            fields["kbdev_neural_support_off"],
        )
    else:
        expect_const(
            "kbase_csf_queue_group_create",
            "kbdev_csf_global_iface_off + csf_glb_group_num_off",
            glb_off + fields["csf_glb_group_num_off"],
        )
        expect_const(
            "kbase_csf_queue_group_create",
            "kbdev_csf_global_iface_off + csf_glb_groups_ptr_off",
            glb_off + fields["csf_glb_groups_ptr_off"],
        )

    # 3. kbase_csf_queue_bind: kctx csf fields, group fields, queue fields (relative to queue->link)
    expect_const("kbase_csf_queue_bind", "kctx_csf_lock_off", fields["kctx_csf_lock_off"])
    expect_const("kbase_csf_queue_bind", "kctx_csf_queue_groups_off", fields["kctx_csf_queue_groups_off"])
    expect_const("kbase_csf_queue_bind", "kctx_csf_queue_list_off", fields["kctx_csf_queue_list_off"])
    expect_const(
        "kbase_csf_queue_bind",
        "kbdev_csf_global_iface_off + csf_glb_groups_ptr_off",
        glb_off + fields["csf_glb_groups_ptr_off"],
    )
    expect_const(
        "kbase_csf_queue_bind",
        "csf_group_info_stream_num_off",
        fields["csf_group_info_stream_num_off"],
    )
    expect_const("kbase_csf_queue_bind", "group_handle_off", fields["group_handle_off"])
    expect_const("kbase_csf_queue_bind", "group_run_state_off", fields["group_run_state_off"])
    expect_const("kbase_csf_queue_bind", "group_bound_queues_off", fields["group_bound_queues_off"])
    qlink = fields["queue_link_off"]
    expect_const("kbase_csf_queue_bind", "queue_link_off", qlink)
    expect_const("kbase_csf_queue_bind", "queue_group_off - queue_link_off", fields["queue_group_off"] - qlink)
    expect_const("kbase_csf_queue_bind", "queue_base_addr_off - queue_link_off", fields["queue_base_addr_off"] - qlink)
    expect_const("kbase_csf_queue_bind", "queue_handle_off - queue_link_off", fields["queue_handle_off"] - qlink)
    expect_const("kbase_csf_queue_bind", "queue_csi_index_off - queue_link_off", fields["queue_csi_index_off"] - qlink)
    expect_const("kbase_csf_queue_bind", "queue_bind_state_off - queue_link_off", fields["queue_bind_state_off"] - qlink)

    # 4. kbase_csf_queue_kick: tlstream, pending_kick_queues/lock, mem_partials, queue/vma offsets
    expect_const("kbase_csf_queue_kick", "kbdev_tlstream_enabled_off", fields["kbdev_tlstream_enabled_off"])
    expect_const("kbase_csf_queue_kick", "kbdev_csf_pending_kick_queues_off", fields["kbdev_csf_pending_kick_queues_off"])
    expect_const("kbase_csf_queue_kick", "kbdev_csf_pending_kick_lock_off", fields["kbdev_csf_pending_kick_lock_off"])
    expect_const("kbase_csf_queue_kick", "kctx_mem_partials_off", fields["kctx_mem_partials_off"])
    expect_const("kbase_csf_queue_kick", "queue_pending_kick_link_off", fields["queue_pending_kick_link_off"])
    expect_const("kbase_csf_queue_kick", "queue_kick_state_off", fields["queue_kick_state_off"])
    expect_const("kbase_csf_queue_kick", "vma_region_queue_off", fields["vma_region_queue_off"])
    expect_const("kbase_csf_queue_kick", "vma_region_flags_off", fields["vma_region_flags_off"])

    # 5. kbase_csf_queue_group_terminate: csf.lock, group_run_state, group_error_fatal, group_timer_work
    expect_const("kbase_csf_queue_group_terminate", "kctx_csf_lock_off", fields["kctx_csf_lock_off"])
    expect_const("kbase_csf_queue_group_terminate", "group_run_state_off", fields["group_run_state_off"])
    expect_const("kbase_csf_queue_group_terminate", "group_error_fatal_off", fields["group_error_fatal_off"])
    expect_const("kbase_csf_queue_group_terminate", "group_timer_work_off", fields["group_timer_work_off"])

    # 6. kbase_ioctl_read_user_page & kbase_mem_flags_change
    expect_const("kbase_ioctl_read_user_page", "kbdev_hwaccess_lock_off", fields["kbdev_hwaccess_lock_off"])
    expect_const("kbase_mem_flags_change", "kctx_reg_lock_off", fields["kctx_reg_lock_off"])

    return checks, errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--hpp",
        default="src/ddk_vulkan_icd/test_stub/ko_profile_layout.hpp",
        help="Path to ko_profile_layout.hpp",
    )
    parser.add_argument(
        "--ll-dir",
        default="build/lifted_ko",
        help="Directory containing lifted_mali_kbase_*.ll files",
    )
    args = parser.parse_args()

    profiles = parse_profile_layouts(args.hpp)
    if not profiles:
        print(f"[FAIL] No KbaseProfileLayout definitions found in {args.hpp}", file=sys.stderr)
        return 1

    total_checks = 0
    all_errors: list[str] = []
    for pname in PROFILE_LL_MAP:
        if pname not in profiles:
            all_errors.append(f"Profile '{pname}' missing from {args.hpp}")
            continue
        checks, errs = verify_profile(pname, profiles[pname], args.ll_dir)
        total_checks += checks
        if errs:
            all_errors.extend(errs)
        else:
            print(f"[PASS] {pname}: {checks}/{checks} IR offset invariants verified against {PROFILE_LL_MAP[pname]}")

    if all_errors:
        for e in all_errors:
            print(f"[FAIL] {e}", file=sys.stderr)
        return 1

    print(f"[PASS] verify_ko_profile_layouts: {total_checks}/{total_checks} total IR offset checks passed across {len(PROFILE_LL_MAP)} CSF profiles.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
