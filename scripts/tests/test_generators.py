#!/usr/bin/env python3
"""Unit tests for panthor2kbase Python generators & hygiene invariants (Wave v58-C)."""

import os
import pathlib
import subprocess
import sys
import tempfile
import tomllib
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


class TestGeneratorsAndPackaging(unittest.TestCase):
    def test_pyproject_toml_valid(self) -> None:
        pyproject = REPO_ROOT / "pyproject.toml"
        self.assertTrue(pyproject.is_file(), "pyproject.toml must exist at repo root")
        data = tomllib.loads(pyproject.read_text(encoding="utf-8"))
        self.assertEqual(data["project"]["name"], "mali-bionic-tools")
        scripts = data["project"]["scripts"]
        for key in ("mali-regen-stubs", "mali-regen-vk-thunks", "mali-extract-debug-syms"):
            self.assertIn(key, scripts)

    def test_gen_bionic_glibc_stubs_deterministic_and_no_duplicates(self) -> None:
        script = REPO_ROOT / "scripts" / "gen_bionic_glibc_stubs.py"
        with tempfile.TemporaryDirectory(prefix="mali_gen_test_") as d1, \
             tempfile.TemporaryDirectory(prefix="mali_gen_test_") as d2:
            for out_dir in (d1, d2):
                res = subprocess.run(
                    [sys.executable, str(script), "--out-dir", out_dir],
                    cwd=str(REPO_ROOT),
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(res.returncode, 0, f"gen_bionic_glibc_stubs failed: {res.stderr}")
            for fname in ("mali_bionic_stubs_autogen.h", "mali_plt_thunks_autogen.h", "mali_plt_thunks_autogen.cpp"):
                b1 = (pathlib.Path(d1) / fname).read_bytes()
                b2 = (pathlib.Path(d2) / fname).read_bytes()
                self.assertGreater(len(b1), 100)
                self.assertEqual(b1, b2, f"Non-deterministic output in {fname}")

    def test_regenerate_all_check_non_mutating(self) -> None:
        script = REPO_ROOT / "scripts" / "regenerate_all.sh"
        env = dict(os.environ)
        env.pop("BASH_ENV", None)
        res = subprocess.run(
            ["bash", str(script), "--check"],
            cwd=str(REPO_ROOT),
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(res.returncode, 0, f"regenerate_all.sh --check failed:\n{res.stdout}\n{res.stderr}")
        self.assertIn("0 drift, non-mutating", res.stdout)


if __name__ == "__main__":
    unittest.main()
