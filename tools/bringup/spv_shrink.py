#!/usr/bin/env python3
"""Lightweight pure-Python SPIR-V delta reducer & feature inspector.

Used as a fallback when prebuilt `spirv-reduce` cannot run due to host glibc
version mismatch (e.g., GLIBC_2.38 binary on Debian 12 GLIBC_2.36). Strips
OpName/OpMemberName/OpString/OpSource/OpLine/OpModuleProcessed/OpNoLine debug
instructions first, then greedily removes non-essential OpDecorate / helper
functions while preserving a target compiler failure signature.
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import tempfile
from typing import List, Tuple

OP_NOP = 0
OP_SOURCE_CONTINUED = 2
OP_SOURCE = 3
OP_SOURCE_EXT = 4
OP_NAME = 5
OP_MEMBER_NAME = 6
OP_STRING = 7
OP_LINE = 8
OP_NO_LINE = 317
OP_MODULE_PROCESSED = 330
DEBUG_OPS = frozenset({
    OP_SOURCE_CONTINUED,
    OP_SOURCE,
    OP_SOURCE_EXT,
    OP_NAME,
    OP_MEMBER_NAME,
    OP_STRING,
    OP_LINE,
    OP_NO_LINE,
    OP_MODULE_PROCESSED,
})


def parse_spv(data: bytes) -> Tuple[Tuple[int, ...], List[Tuple[int, Tuple[int, ...]]]]:
    words = struct.unpack(f"<{len(data)//4}I", data[: (len(data) // 4) * 4])
    hdr = words[:5]
    insns: List[Tuple[int, Tuple[int, ...]]] = []
    i = 5
    while i < len(words):
        wc = words[i] >> 16
        op = words[i] & 0xFFFF
        if wc == 0 or i + wc > len(words):
            break
        insns.append((op, words[i : i + wc]))
        i += wc
    return hdr, insns


def serialize_spv(hdr: Tuple[int, ...], insns: List[Tuple[int, Tuple[int, ...]]]) -> bytes:
    out = list(hdr)
    for _, w in insns:
        out.extend(w)
    return struct.pack(f"<{len(out)}I", *out)


def reproduces(compiler: str, spv_bytes: bytes, match_str: str, env: dict, timeout: int = 20) -> bool:
    with tempfile.NamedTemporaryFile(suffix=".spv", delete=False) as tf:
        tf.write(spv_bytes)
        p = tf.name
    try:
        proc = subprocess.run([compiler, p], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=timeout)
        combined = (proc.stderr or "") + "\n" + (proc.stdout or "")
        return proc.returncode != 0 and (not match_str or match_str in combined)
    except subprocess.TimeoutExpired:
        return False
    finally:
        if os.path.exists(p):
            os.remove(p)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("compiler")
    ap.add_argument("input_spv")
    ap.add_argument("--out", required=True)
    ap.add_argument("--match", default="", help="Substring that must remain in stderr/stdout")
    ap.add_argument("--jit-cache", required=True)
    args = ap.parse_args()

    env = os.environ.copy()
    env["MALI_AOT_JIT_CACHE"] = args.jit_cache

    orig = open(args.input_spv, "rb").read()
    hdr, insns = parse_spv(orig)
    orig_insns = len(insns)

    if not reproduces(args.compiler, orig, args.match, env):
        print("Input shader does not reproduce target failure.")
        return 1

    # Pass 1: Strip all debug/metadata instructions
    cur = [(op, w) for op, w in insns if op not in DEBUG_OPS]
    if reproduces(args.compiler, serialize_spv(hdr, cur), args.match, env):
        insns = cur

    # Pass 2: Try removing non-entry OpFunction..OpFunctionEnd helper blocks (if multiple functions)
    fn_spans = []
    start = None
    for idx, (op, _) in enumerate(insns):
        if op == 54:  # OpFunction
            start = idx
        elif op == 56 and start is not None:  # OpFunctionEnd
            fn_spans.append((start, idx + 1))
            start = None
    if len(fn_spans) > 1:
        for s_idx, e_idx in reversed(fn_spans):
            cand = insns[:s_idx] + insns[e_idx:]
            if reproduces(args.compiler, serialize_spv(hdr, cand), args.match, env):
                insns = cand

    out_bytes = serialize_spv(hdr, insns)
    with open(args.out, "wb") as f:
        f.write(out_bytes)
    print(f"Shrunk {os.path.basename(args.input_spv)}: {len(orig)}B ({orig_insns} ops) -> {len(out_bytes)}B ({len(insns)} ops) -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
