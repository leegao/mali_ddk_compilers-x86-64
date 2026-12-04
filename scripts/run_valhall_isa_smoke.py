#!/usr/bin/env python3
"""Guarded multi-DDK 5-probe Valhall ISA regression & determinism smoke suite.

Runs 5 representative SPIR-V probes (nop, cs_iadd, cs_and, cs_branch, bcn_bc7)
against a lifted Mali Valhall DDK compiler binary, verifying:
  1. Exit code 0 and non-empty ISA binary output for every probe;
  2. Back-to-back bit-exact SHA-256 determinism (pass 1 == pass 2);
  3. Optional comparison against a reference hash manifest (--ref).

When --skip-if-missing is passed and the compiler binary is absent, exits 0
cleanly so local builds without optional DDK variants remain scoped to r54p3.
"""
import argparse
import hashlib
import os
import subprocess
import sys
import tempfile

DEFAULT_PROBES = [
    "nop.spv",
    "corpus_synth_probes/cs_iadd.spv",
    "corpus_synth_probes/cs_and.spv",
    "corpus_synth_probes/cs_branch.spv",
    "bcn_bc7.spv",
]


def compile_probe(compiler: str, spv_path: str, out_bin: str, timeout_s: int) -> tuple[int, int, str]:
    if os.path.exists(out_bin):
        os.remove(out_bin)
    res = subprocess.run(
        [compiler, spv_path, "--emit", "isa-bin", "-o", out_bin],
        capture_output=True,
        timeout=timeout_s,
    )
    data = open(out_bin, "rb").read() if os.path.exists(out_bin) else b""
    return res.returncode, len(data), hashlib.sha256(data).hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description="5-probe Valhall ISA smoke & determinism check")
    ap.add_argument("--compiler", required=True, help="Path to lifted ddk_*_compiler binary")
    ap.add_argument("--variant", default="unknown", help="Variant tag for logging")
    ap.add_argument("--ref", default="", help="Optional reference SHA-256 file to compare against")
    ap.add_argument("--write-ref", default="", help="Optional output path to record SHA-256 table")
    ap.add_argument("--skip-if-missing", action="store_true", help="Exit 0 if compiler binary is absent")
    ap.add_argument("--timeout", type=int, default=180, help="Per-probe timeout in seconds")
    args = ap.parse_args()

    if not os.path.isfile(args.compiler) or not os.access(args.compiler, os.X_OK):
        if args.skip_if_missing:
            print(f"[SKIP] {args.variant}: compiler not present at {args.compiler}")
            return 0
        print(f"[FAIL] {args.variant}: compiler missing or not executable: {args.compiler}", file=sys.stderr)
        return 1

    ref_map: dict[str, str] = {}
    if args.ref and os.path.isfile(args.ref):
        for line in open(args.ref):
            parts = line.strip().split()
            if len(parts) >= 4 and parts[3].startswith("sha256="):
                ref_map[parts[0]] = parts[3].split("=", 1)[1]

    records: list[str] = []
    with tempfile.TemporaryDirectory(prefix="valhall_isa_smoke_") as tmpdir:
        out_bin = os.path.join(tmpdir, "probe_out.bin")
        for probe in DEFAULT_PROBES:
            if not os.path.isfile(probe):
                print(f"[FAIL] {args.variant}: missing probe file {probe}", file=sys.stderr)
                return 1
            rc1, len1, h1 = compile_probe(args.compiler, probe, out_bin, args.timeout)
            if rc1 != 0 or len1 == 0:
                print(f"[FAIL] {args.variant} {probe}: rc={rc1} bin_len={len1}", file=sys.stderr)
                return 1
            rc2, len2, h2 = compile_probe(args.compiler, probe, out_bin, args.timeout)
            if rc2 != 0 or len2 != len1 or h2 != h1:
                print(
                    f"[FAIL] {args.variant} {probe}: nondeterministic output "
                    f"pass1=({rc1},{len1},{h1}) pass2=({rc2},{len2},{h2})",
                    file=sys.stderr,
                )
                return 1
            name = os.path.basename(probe)
            if name in ref_map and ref_map[name] != h1:
                print(
                    f"[FAIL] {args.variant} {name}: SHA-256 mismatch "
                    f"expected={ref_map[name]} got={h1}",
                    file=sys.stderr,
                )
                return 1
            line = f"{name} rc={rc1} bin_len={len1} sha256={h1}"
            records.append(line)
            print(f"[OK] {args.variant} {line}")

    if args.write_ref:
        os.makedirs(os.path.dirname(os.path.abspath(args.write_ref)), exist_ok=True)
        with open(args.write_ref, "w") as f:
            f.write("\n".join(records) + "\n")

    print(f"[PASS] {args.variant}: {len(records)}/{len(DEFAULT_PROBES)} Valhall ISA probes deterministic & non-empty")
    return 0


if __name__ == "__main__":
    sys.exit(main())
