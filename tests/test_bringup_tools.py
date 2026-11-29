#!/usr/bin/env python3
"""Unit tests for tools/bringup/ AArch64 decoders and optional live-DDK probe checks."""

from __future__ import annotations

import os
import sys
import unittest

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


if __name__ == "__main__":
    unittest.main()
