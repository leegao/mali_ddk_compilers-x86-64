#!/usr/bin/env python3
"""Unit tests for tools/bringup/ AArch64 decoders and optional live-DDK probe checks."""

from __future__ import annotations

import os
import sys
import unittest
from pathlib import Path

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "tools", "bringup"))

from elf_aarch64 import (
    decode_add_imm64,
    decode_adrp,
    decode_b,
    decode_bl,
    decode_cbz_cbnz32,
    decode_ldp_uoff64,
    decode_ldr_uoff32,
    decode_ldr_uoff64,
    decode_ldrb_uoff,
    decode_str_uoff64,
    decode_tbnz32,
)
from ddk_probe import probe_ddk
from pass_recover import recover_passes


class TestElfAArch64Decoders(unittest.TestCase):
    def test_r38p1_deserialize_instructions(self) -> None:
        # Verified instructions from libGLES_mali-corat-mtk-r38p1.so cmpbe_v2_deserialize_MBS2_to_C
        self.assertEqual(decode_ldp_uoff64(0xA9470801), (1, 2, 0, 112))
        self.assertEqual(decode_bl(0x017FE900, 0x97F950D0), 0x01652C40)
        self.assertEqual(decode_bl(0x017FE914, 0x97F94FC7), 0x01652830)
        self.assertEqual(decode_cbz_cbnz32(0x017FE918, 0x34000680), (False, 0, 0x017FE9E8))
        self.assertEqual(decode_adrp(0x017FE940, 0x90FFF2A1), (1, 0x01652000))
        self.assertEqual(decode_add_imm64(0x9126C021), (1, 1, 2480))
        self.assertEqual(decode_bl(0x017FE948, 0x9404EC72), 0x01939B10)
        self.assertEqual(decode_bl(0x017FE958, 0x9404EC7E), 0x01939B50)

    def test_spirv_flag_idioms(self) -> None:
        # r38p1: ldrb w8, [x28, #191]; cbnz w8, #24 -> ldr x8, [x29, #120]; str x28, [x8, #1032]
        self.assertEqual(decode_ldrb_uoff(0x3942FF88), (8, 28, 191))
        self.assertEqual(decode_cbz_cbnz32(0x017FC314, 0x350000C8), (True, 8, 0x017FC32C))
        self.assertEqual(decode_ldr_uoff64(0xF9403FA8), (8, 29, 120))
        self.assertEqual(decode_str_uoff64(0xF902051C), (28, 8, 1032))
        # r54p3: tbnz w8, #0, #16
        self.assertEqual(decode_tbnz32(0x01C9F5B4, 0x37000088), (8, 0, 0x01C9F5C4))
        # r38p1 prologue: ldr w1, [x0, #136]
        self.assertEqual(decode_ldr_uoff32(0xB9408801), (1, 0, 136))
        # tail branch
        self.assertEqual(decode_b(0x01AA5E60, 0x14000378), 0x01AA6C40)


class TestOptionalLiveDdkProbes(unittest.TestCase):
    def test_present_ddks_probe_without_warnings(self) -> None:
        cases = [
            ("ddk/libGLES_mali-ares-mtk-r32p1-jm.so", 0x70, 0x88, 0xBD, 1),
            ("ddk/libGLES_mali.so", 0x78, 0x98, 0xD6, 0),
            ("ddk/libGLES_mali.r44p1.so", 0x78, 0x98, 0xD8, 1),
            ("ddk/libGLES_mali-corat-mtk-r38p1.so", 0x70, 0x88, 0xBF, 1),
            ("ddk/libGLES_mali-dash-mtk-r49p1.so", 0x80, 0xA0, 0xE0, 1),
            ("ddk/libGLES_mali-X6871-mtk-r54p1.so", 0x78, 0x98, 0xD6, 0),
            ("ddk/libGLES_mali-lava-mtk-r44p1.so", 0x78, 0x98, 0xD8, 1),
            ("ddk/libGLES_mali-rothko-mtk-r44p1.so", 0x78, 0x98, 0xD8, 1),
            ("ddk/libGLES_mali-OP5AA5L1-mtk-r49p1.so", 0x80, 0xA0, 0xE0, 1),
        ]
        for rel, exp_malloc, exp_gpu, exp_spv, exp_ok in cases:
            path = os.path.join(REPO_ROOT, rel)
            if not os.path.exists(path):
                continue
            info = probe_ddk(path)
            self.assertEqual(info["warnings"], [], f"{rel}: unexpected warnings")
            self.assertEqual(info["abi"]["ctx_malloc_offset"], exp_malloc)
            self.assertEqual(info["abi"]["ctx_gpu_id_offset"], exp_gpu)
            self.assertEqual(info["abi"]["ctx_spirv_flag_offset"], exp_spv)
            self.assertEqual(info["abi"]["mempool_init_ok_val"], exp_ok)
            rec = recover_passes(path)
            self.assertGreaterEqual(len(rec["lir_passes"]), 40)




class TestPicJumpTableRecovery(unittest.TestCase):
    def test_on_variable_pic_jump_table_mov_tracking(self):
        """Verify bionic2llvm tracks MOV idx_reg, src_reg before CMP in SPIR2LIR::on_Variable."""
        passes_cpp = (Path(REPO_ROOT) / "src" / "bionic2llvm" / "lifting" / "pic_jump_table.cpp").read_text()
        self.assertIn("cur_idx_reg = d_up.rm;", passes_cpp)
        self.assertIn("if (d_up.writesGpr(cur_idx_reg))", passes_cpp)

        so_path = Path(REPO_ROOT) / "ddk" / "libGLES_mali.so"
        if not so_path.exists():
            self.skipTest("ddk/libGLES_mali.so not present")
        import struct
        elf = so_path.read_bytes()
        # 0x01de7b94: CMP w26, #12; 0x01de7bb4: MOV w9, w26; 0x01de7bc4: LDRB w12, [x10, x9]
        w_cmp = struct.unpack_from("<I", elf, 0x01de7b94)[0]
        w_mov = struct.unpack_from("<I", elf, 0x01de7bb4)[0]
        w_ldrb = struct.unpack_from("<I", elf, 0x01de7bc4)[0]
        self.assertEqual(w_cmp & 0x7F80001F, 0x7100001F)
        self.assertEqual((w_cmp >> 5) & 31, 26)
        self.assertEqual((w_cmp >> 10) & 0xFFF, 12)
        self.assertEqual(w_mov & 0x7FE0FFE0, 0x2A0003E0)
        self.assertEqual(w_mov & 31, 9)
        self.assertEqual((w_mov >> 16) & 31, 26)
        self.assertEqual((w_ldrb >> 16) & 31, 9)
        # Verify entry idx=2 in .rodata table 0x40ee74 (base 0x1de7bd4) resolves to 0x01de7c50
        targets = [0x01de7bd4 + (elf[0x40ee74 + i] << 2) for i in range(13)]
        self.assertEqual(len(targets), 13)
        self.assertEqual(targets[2], 0x01de7c50)


class TestBifrostBringup(unittest.TestCase):
    def test_flare_r32p1_bifrost_probe_and_passes(self):
        so_path = Path(REPO_ROOT) / "ddk" / "libGLES_mali-flare-mtk-r32p1-bifrost.so"
        if not so_path.exists():
            self.skipTest("flare r32p1-bifrost not present")
        from ddk_audit import audit_ddk
        res = audit_ddk(str(so_path))
        self.assertTrue(res["ok"], f"Audit issues: {res['issues']}")
        self.assertEqual(res["chunks_ver"], 32)
        self.assertEqual(res["default_gpu_id"], 0x120100)
        self.assertGreaterEqual(res["lir"], 37)
        self.assertGreaterEqual(res["legacy"], 20)
        self.assertGreaterEqual(res["mfp"], 25)

    def test_exynos_r38p1_bifrost_starlte_audit(self):
        so_path = Path(REPO_ROOT) / "ddk" / "libGLES_mali-exynos9810-exynose-r38p1-bifrost.so"
        if not so_path.exists():
            self.skipTest("exynos9810 r38p1-bifrost not present")
        from ddk_audit import audit_ddk
        res = audit_ddk(str(so_path))
        self.assertTrue(res["ok"], f"Audit issues: {res['issues']}")
        self.assertEqual(res["chunks_ver"], 38)
        self.assertEqual(res["default_gpu_id"], 0x0e0001)
        self.assertGreaterEqual(res["lir"], 40)
        self.assertGreaterEqual(res["legacy"], 15)
        self.assertGreaterEqual(res["mfp"], 25)


if __name__ == "__main__":
    unittest.main()
