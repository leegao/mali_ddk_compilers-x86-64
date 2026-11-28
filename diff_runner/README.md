# Single-Function Differential Runner (`diff_runner`)

A standalone unit-function differential harness that compares **`bionic2llvm` AOT/JIT execution** on x86-64 against **reference AArch64 execution under `qemu-aarch64-static`** for individual functions inside an AArch64 shared library (e.g. `ddk/libGLES_mali.so`).

## How It Works

Both runners construct the exact same guest address space:
- **`libGLES_mali.so`** mapped via `PT_LOAD` at `0x400000000` with identical `R_AARCH64_RELATIVE` relocations.
- **Guest stack** mapped at `0x700000000` (8 MiB, default `sp = 0x7007f0000`).
- **Pre-populated / watched memory regions** (`--mem <addr>:<hex>`, `--watch <addr>:<len>`) mapped at identical guest addresses.

`aot_unit_runner` loads `libmali_jit.so` (`mali_jit_init_session` + `mali_jit_compile_subgraph`) to lift and run the target RVA on x86-64. `qemu_unit_harness` is a freestanding static AArch64 ELF (raw Linux syscalls, zero libc/sysroot dependency) that invokes the original AArch64 machine code directly via an inline-assembly trampoline under `qemu-aarch64-static`. `diff_runner.py` compares AAPCS64 return registers (`x0`, `x1`, `v0..v7`), callee-saved GPRs (`x19..x28`), `sp`, and all watched memory regions.

## Building

```bash
# 1. Build host aot_unit_runner (and qemu_unit_harness if clang+ld.lld or aarch64-linux-gnu-gcc is on PATH):
cmake -S diff_runner -B diff_runner/build
cmake --build diff_runner/build

# 2. If using the clang+lld bundled inside llvm-mingw:
CLANG_AARCH64=/path/to/llvm-mingw/bin/clang \
  bash diff_runner/build_qemu_harness.sh diff_runner/build/qemu_unit_harness
```

## Usage

Single test case with explicit registers and memory (note: `--cache-dir` must be on an executable filesystem):
```bash
python3 diff_runner/diff_runner.py \
  --so ddk/libGLES_mali.so \
  --rva 0x2e99cd0 \
  --aot-runner diff_runner/build/aot_unit_runner \
  --jit-lib build/libmali_jit.so \
  --cache-dir .diff_jit_cache \
  --qemu /path/to/qemu-aarch64-static \
  --qemu-harness diff_runner/build/qemu_unit_harness \
  --reg x0=0x810001000 --reg x1=0x810001100 --reg x8=0x810001200 \
  --mem 0x810001000:f0ff0000000000001000000000000000 \
  --mem 0x810001100:50000000000000001000000000000000 \
  --watch 0x810001200:16
```

Differential fuzzing (20 randomized + edge-case inputs on `x0`, `x1`):
```bash
python3 diff_runner/diff_runner.py \
  --so ddk/libGLES_mali.so \
  --rva 0x2daec00 \
  --aot-runner diff_runner/build/aot_unit_runner \
  --jit-lib build/libmali_jit.so \
  --qemu /path/to/qemu-aarch64-static \
  --qemu-harness diff_runner/build/qemu_unit_harness \
  --fuzz 20 --fuzz-regs x0,x1 --seed 7
```
