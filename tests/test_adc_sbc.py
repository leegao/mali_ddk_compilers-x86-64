#!/usr/bin/env python3
"""Regression test for AArch64 ADC/ADCS/SBC/SBCS lifting in bionic2llvm."""

import os
import subprocess
import sys
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIONIC2LLVM = os.path.join(REPO_ROOT, "build", "bionic2llvm")
LIBMALI = os.path.join(REPO_ROOT, "ddk", "libGLES_mali.so")
COMPILER = os.path.join(REPO_ROOT, "build", "ddk_google_r54p3_compiler")
SAMPLE_SPV = os.path.join(
    os.path.dirname(REPO_ROOT),
    "spirv_sample_250",
    "001_frag_f7f1f06655ad58665ebe468ff560077f52fd21cd5761dd4881de1c82d29bf6ee.spv",
)


class TestAdcSbcLifting(unittest.TestCase):
    def test_adc_emitted_in_apint_addmul(self):
        if not (os.path.exists(BIONIC2LLVM) and os.path.exists(LIBMALI)):
            self.skipTest("bionic2llvm or ddk/libGLES_mali.so not present")
        res = subprocess.run(
            [BIONIC2LLVM, "--dump-fn", LIBMALI, "0x02e8f440", "--ir-only"],
            capture_output=True,
            text=True,
            check=True,
        )
        # 0x02e8f4ec (adc x16, x16, x6) and 0x02e8f4fc (adc x15, x16, x17)
        # must emit flag_c loads and two-step add with carry-in.
        self.assertGreaterEqual(res.stdout.count("%adc_c_"), 2)
        self.assertGreaterEqual(res.stdout.count("%adc_cin_"), 2)
        self.assertGreaterEqual(res.stdout.count("%adc_r_"), 2)

    def test_emit_llvm_ir_regression(self):
        if not (os.path.exists(COMPILER) and os.path.exists(SAMPLE_SPV)):
            self.skipTest("ddk_google_r54p3_compiler or sample shader not present")
        res = subprocess.run(
            [COMPILER, SAMPLE_SPV, "--emit", "llvm-ir"],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, msg=res.stderr[-500:])
        self.assertIn("define ", res.stdout)


if __name__ == "__main__":
    unittest.main()
