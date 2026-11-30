#!/usr/bin/env python3
"""Unit and integration tests for tools/seeds (RCC closure & vtable recovery)."""

import os
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, REPO_ROOT)

from tools.seeds.elf_reloc import load_elf
from tools.seeds.vtable_finder import extract_tables
from tools.seeds.rcc_closure import (
    compute_rcc_closure,
    evaluate_against_ground_truth,
    harvest_jit_cache_rvas,
    load_rva_file,
    write_seed_file,
)


class TestSeedsTool(unittest.TestCase):
    def test_harvest_jit_cache_rvas(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("jit_rva_02c61900.so", "jit_rva_0010abcd.so", "unrelated.so"):
                open(os.path.join(td, name), "wb").close()
            rvas = harvest_jit_cache_rvas(td)
            self.assertEqual(rvas, [0x0010ABCD, 0x02C61900])

    def test_write_and_load_rva_file(self):
        with tempfile.TemporaryDirectory() as td:
            p = os.path.join(td, "seeds.txt")
            n = write_seed_file(p, [0x3000, 0x1000, 0x3000], build_id="abcdef123456", tag="test_ddk")
            self.assertEqual(n, 2)
            loaded = load_rva_file(p)
            self.assertEqual(loaded, [0x1000, 0x3000])

    def test_google_r54p3_rcc_recall(self):
        so = os.path.join(REPO_ROOT, "ddk", "libGLES_mali.so")
        gt = os.path.join(REPO_ROOT, "aot_seeds.txt")
        bs = os.path.join(REPO_ROOT, "src", "ddk_compiler", "profiles", "bootstrap_seeds_google_r54p3.txt")
        if not (os.path.isfile(so) and os.path.isfile(gt)):
            self.skipTest("google_r54p3 .so or aot_seeds.txt not present")
        elf = load_elf(so)
        self.assertGreater(len(elf.rel_relative), 10000)
        tables = extract_tables(elf)
        self.assertGreater(len(tables.vtables), 1000)
        res = compute_rcc_closure(elf, extra_seeds=load_rva_file(bs), tables=tables)
        ev = evaluate_against_ground_truth(elf, res, load_rva_file(gt))
        # Stage 1-3 static RCC must achieve >= 85% recall on empirical ground truth
        self.assertGreaterEqual(ev["recall_pct"], 85.0, f"Low recall: {ev}")

    def test_stripped_mtk_r54p1_X6871_vtable_recovery(self):
        so = os.path.join(REPO_ROOT, "ddk", "libGLES_mali-X6871-mtk-r54p1.so")
        bs = os.path.join(REPO_ROOT, "src", "ddk_compiler", "profiles", "bootstrap_seeds_mtk-r54p1-X6871.txt")
        if not os.path.isfile(so):
            self.skipTest("mtk-r54p1-X6871 .so not present")
        proc = subprocess.run(
            [sys.executable, os.path.join(REPO_ROOT, "tools", "seeds", "cli.py"),
             "analyze", "--so", so, "--bootstrap-seeds", bs, "--json"],
            capture_output=True, text=True, check=True,
        )
        import json
        st = json.loads(proc.stdout)
        self.assertGreater(st["total_vtables"], 2000)
        self.assertGreater(st["triggered_vtables"], 500)
        self.assertGreater(st["closure_funcs"], 10000)


    def test_vtable_hops_monotonicity(self):
        so = os.path.join(REPO_ROOT, "ddk", "libGLES_mali.so")
        bs = os.path.join(REPO_ROOT, "src", "ddk_compiler", "profiles", "bootstrap_seeds_google_r54p3.txt")
        if not os.path.isfile(so):
            self.skipTest("google_r54p3 .so not present")
        elf = load_elf(so)
        tables = extract_tables(elf)
        seeds = load_rva_file(bs)
        r0 = compute_rcc_closure(elf, extra_seeds=seeds, vtable_hops=0, prune_debug=True, tables=tables)
        r1 = compute_rcc_closure(elf, extra_seeds=seeds, vtable_hops=1, prune_debug=True, tables=tables)
        r2 = compute_rcc_closure(elf, extra_seeds=seeds, vtable_hops=2, prune_debug=True, tables=tables)
        self.assertLess(len(r0.funcs), len(r1.funcs))
        self.assertLess(len(r1.funcs), len(r2.funcs))
        self.assertGreater(len(r1.funcs), 8000)


if __name__ == "__main__":
    unittest.main()
