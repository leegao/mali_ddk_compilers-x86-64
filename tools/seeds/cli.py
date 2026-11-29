#!/usr/bin/env python3
"""Standalone CLI for tools/seeds (out-of-loop AOT closure bootstrapping).

Subcommands:
  analyze      Inspect vtables, fn-ptr tables, and RCC closure statistics for a DDK .so.
  emit-seeds   Compute RCC closure and write a deterministic bootstrap/AOT seed file.
  eval         Evaluate RCC closure recall and Vulkan/GLES contamination vs. ground truth.
  harvest-jit  Merge JIT-cache RVAs (Stage 4 PGO) + their RCC closure into a seed file.
"""

from __future__ import annotations

import argparse
import json
import os
import sys

# Allow running directly as `python3 tools/seeds/cli.py ...`
_REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

from tools.seeds.elf_reloc import load_elf
from tools.seeds.rcc_closure import (
    compute_rcc_closure,
    evaluate_against_ground_truth,
    harvest_jit_cache_rvas,
    load_rva_file,
    write_seed_file,
)


def _cmd_analyze(args: argparse.Namespace) -> int:
    elf = load_elf(args.so)
    extra = load_rva_file(args.bootstrap_seeds) if args.bootstrap_seeds else []
    res = compute_rcc_closure(elf, extra_seeds=extra, max_funcs=args.max_funcs, vtable_hops=args.vtable_hops, prune_debug=args.prune_debug)
    st = res.stats
    if args.json:
        print(json.dumps(st.__dict__, indent=2))
    else:
        print(f"=== RCC Analysis: {os.path.basename(args.so)} (build-id {st.build_id}) ===")
        print(f"  ELF .eh_frame funcs   : {st.total_eh_funcs}")
        print(f"  Static vtables (V_all): {st.total_vtables} (triggered: {st.triggered_vtables})")
        print(f"  Fn-ptr tables (T_fn)  : {st.total_fnptr_tables} (triggered: {st.triggered_fnptr_tables})")
        print(f"  Root seeds (R0)       : {st.root_seeds}")
        print(f"  RCC closure funcs     : {st.closure_funcs} (in {st.elapsed_sec:.2f}s)")
        print(f"    direct edges        : {st.direct_edges}")
        print(f"    vtable slot adds    : {st.vtable_slot_adds}")
        print(f"    fn-ptr slot adds    : {st.fnptr_slot_adds}")
        print(f"    callback adds       : {st.callback_adds}")
        print(f"    banned skips (ICD)  : {st.banned_skips}")
    return 0


def _cmd_emit(args: argparse.Namespace) -> int:
    elf = load_elf(args.so)
    extra = load_rva_file(args.bootstrap_seeds) if args.bootstrap_seeds else []
    res = compute_rcc_closure(elf, extra_seeds=extra, max_funcs=args.max_funcs, vtable_hops=args.vtable_hops, prune_debug=args.prune_debug)
    n = write_seed_file(args.out, res.funcs, build_id=elf.build_id[:12], tag=args.tag or "")
    print(f"Wrote {n} RCC seed RVAs -> {args.out} ({res.stats.elapsed_sec:.2f}s)")
    return 0


def _cmd_eval(args: argparse.Namespace) -> int:
    elf = load_elf(args.so)
    extra = load_rva_file(args.bootstrap_seeds) if args.bootstrap_seeds else []
    gt = load_rva_file(args.ground_truth)
    res = compute_rcc_closure(elf, extra_seeds=extra, max_funcs=args.max_funcs, vtable_hops=args.vtable_hops, prune_debug=args.prune_debug)
    ev = evaluate_against_ground_truth(elf, res, gt)
    payload = {"stats": res.stats.__dict__, "eval": ev}
    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        print(f"=== RCC Evaluation: {os.path.basename(args.so)} ===")
        print(f"  Closure size      : {ev['closure_size']} funcs ({res.stats.elapsed_sec:.2f}s)")
        print(f"  Ground-truth size : {ev['ground_truth_count']} funcs")
        print(f"  Overlap / Recall  : {ev['overlap_count']}/{ev['ground_truth_count']} ({ev['recall_pct']:.2f}%)")
        if ev["symbolicated_funcs"]:
            print(f"  ICD contamination : {ev['icd_contaminated']}/{ev['closure_size']} ({ev['contamination_pct']:.2f}%)")
    return 0


def _cmd_harvest(args: argparse.Namespace) -> int:
    elf = load_elf(args.so)
    base = load_rva_file(args.base_seeds) if args.base_seeds else []
    jit_rvas = harvest_jit_cache_rvas(args.jit_cache_dir)
    res = compute_rcc_closure(elf, extra_seeds=base + jit_rvas, max_funcs=args.max_funcs, vtable_hops=args.vtable_hops, prune_debug=args.prune_debug)
    n = write_seed_file(
        args.out,
        res.funcs,
        build_id=elf.build_id[:12],
        tag=args.tag or "",
        note=f"base={len(base)} jit_harvested={len(jit_rvas)}",
    )
    print(f"Harvested {len(jit_rvas)} JIT RVAs -> merged {n} total RCC seeds -> {args.out}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(prog="tools/seeds", description="Standalone AOT seed bootstrapping (RCC).")
    sub = ap.add_subparsers(dest="cmd", required=True)

    for name, fn in (("analyze", _cmd_analyze), ("emit-seeds", _cmd_emit), ("eval", _cmd_eval), ("harvest-jit", _cmd_harvest)):
        p = sub.add_parser(name)
        p.add_argument("--so", required=True, help="Path to libGLES_mali*.so")
        p.add_argument("--max-funcs", type=int, default=25000, help="Safety cap on closure size")
        p.add_argument("--vtable-hops", type=int, default=-1, help="Max vtable expansion hops (-1 = unbounded)")
        p.add_argument("--prune-debug", action="store_true", help="Prune virtual dump()/print()/verify() methods")
        if name in ("analyze", "emit-seeds", "eval"):
            p.add_argument("--bootstrap-seeds", default="", help="Optional pass/host seed RVA file")
        if name in ("analyze", "eval"):
            p.add_argument("--json", action="store_true", help="Emit JSON output")
        if name in ("emit-seeds", "harvest-jit"):
            p.add_argument("--out", required=True, help="Output seed file path")
            p.add_argument("--tag", default="", help="Optional DDK tag for header metadata")
        if name == "eval":
            p.add_argument("--ground-truth", required=True, help="Empirical ground-truth seed file (e.g., aot_seeds.txt)")
        if name == "harvest-jit":
            p.add_argument("--base-seeds", default="", help="Optional existing seed file to merge with")
            p.add_argument("--jit-cache-dir", required=True, help="Directory containing jit_rva_*.so files")
        p.set_defaults(func=fn)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
