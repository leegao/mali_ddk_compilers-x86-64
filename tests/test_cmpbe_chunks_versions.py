#!/usr/bin/env python3
"""Verify auto-generated versioned cmpbe_chunks headers stay in sync and pass layout assertions."""

from __future__ import annotations

import os
import subprocess
import sys
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class TestCmpbeChunksVersions(unittest.TestCase):
    def test_generated_headers_are_up_to_date(self) -> None:
        res = subprocess.run(
            [sys.executable, os.path.join(REPO_ROOT, "scripts", "gen_cmpbe_chunks.py"), "--check"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)

    def test_all_versions_pass_c_and_cpp_static_asserts(self) -> None:
        for ver in (32, 38, 44, 49, 54, 55):
            src = '#include "cmpbe_chunks.h"\nint dummy_v = CMPBE_CHUNKS_ACTIVE_VERSION;\n'
            for compiler, std in (("cc", "-std=c11"), ("c++", "-std=c++17")):
                lang = "c" if compiler == "cc" else "c++"
                res = subprocess.run(
                    [compiler, std, "-Wall", "-Wextra", f"-I{REPO_ROOT}", f"-DCMPBE_CHUNKS_VERSION={ver}", "-x", lang, "-fsyntax-only", "-"],
                    input=src,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(res.returncode, 0, msg=f"version {ver} ({compiler}): {res.stderr}")

    def test_legacy_r54p3_macro_maps_to_v54(self) -> None:
        src = (
            '#define CMPBE_LAYOUT_R54P3 1\n'
            '#include "cmpbe_chunks.h"\n'
            'static_assert(CMPBE_CHUNKS_ACTIVE_VERSION == 54, "legacy macro maps to 54");\n'
            'static_assert(sizeof(cmpbe_chunk_EBIN) == 0x70, "r54p3 EBIN size");\n'
            'static_assert(sizeof(cmpbe_chunk_SYMB) == 0xc8, "r54p3 SYMB size");\n'
        )
        res = subprocess.run(
            ["c++", "-std=c++17", f"-I{REPO_ROOT}", "-x", "c++", "-fsyntax-only", "-"],
            input=src,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, msg=res.stderr)


if __name__ == "__main__":
    unittest.main()
