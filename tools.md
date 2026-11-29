# tools.md — Binaries, Build Rules, Flags & Environment Variables

This document describes every binary, static/shared library, and bringup CLI in
the `mali_ddk_compilers-x86-64` repository, every CMake build rule and option,
and every command-line flag and runtime environment variable (`getenv`).

The project lifts AArch64 Android Bionic `libGLES_mali*.so` (and
`libc++_shared.so`) drivers into native x86-64 executables across three Mali
architectural families:
- **Valhall CSF** (`r38p1`, `r44p1` ×3 OEMs, `r49p1` ×2 OEMs, `r54p1`, `r54p3`) via `oracle_runtime/`
- **Valhall Job Manager** (`mtk_r32p1_jm-ares`, Mali-G77) via `oracle_runtime/`
- **Bifrost Job Manager** (`mtk_r32p1_bifrost-flare`, `exynos_r38p1_bifrost-starlte`) via isolated `bifrost_oracle_runtime/`

---

## 1. Build System (CMake)

Top-level file: `CMakeLists.txt`.

```sh
# Standard build (minimal closure + runtime fallback JIT)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j "$(nproc)"
ctest --test-dir build --output-on-failure

# Release build (optimized, JIT-free, full-closure lifted compiler)
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release \
  -DMALI_ORACLE_OPTIMIZED=ON \
  -DMALI_ORACLE_FULL_CLOSURE=ON \
  -DMALI_AOT_LIFT_JOBS=8 -DMALI_AOT_COMPILE_JOBS=16
cmake --build build-release --target ddk_exynos_r38p1_bifrost-starlte_compiler -j "$(nproc)"
```

### 1.1 Targets & Build Rules

| Target | Type | Produced Artifact | Notes |
| --- | --- | --- | --- |
| `valhall_disasm` | STATIC lib | `libvalhall_disasm.a` | Default (`v55`) Valhall ISA disassembler (`disassemble.c`). |
| `valhall_disasm_v{32,38,44,49,54}` | STATIC lib | `libvalhall_disasm_v<V>.a` | Release-versioned Valhall disassemblers compiled with `-DCMPBE_CHUNKS_VERSION=<V>`. |
| `bifrost_disasm_v{32,38}` | STATIC lib | `libbifrost_disasm_v<V>.a` | Isolated Bifrost 128-bit clause header decoder + MBS2 metadata dumper (`bifrost_oracle_runtime/bifrost_disasm.c`). |
| `mali_r55p0_pass_runner` | executable | `mali_r55p0_pass_runner` | Native x86-64 multi-layer pass oracle for `libMali-Gxx_r55p0-00rel0.so`. Always built. |
| `bionic2llvm` | executable | `bionic2llvm` | AArch64→LLVM-IR & x86-64 object lifter. Built when LLVM 21 is found. |
| `mali_jit` | SHARED lib | `libmali_jit.so` | Runtime fallback JIT (omitted when `MALI_ORACLE_FULL_CLOSURE=ON`). |
| `mali_trace` | STATIC lib | `libmali_trace.a` | Structured pass-trace recorder/classifier/emitter library. |
| `ddk_google_r54p3_compiler` | executable | `ddk_google_r54p3_compiler` | Lifted Valhall CSF oracle for Pixel 10 `r54p3` (`CMPBE_CHUNKS_VERSION=54`). |
| `ddk_mtk_r32p1_jm-ares_compiler` | executable | `ddk_mtk_r32p1_jm-ares_compiler` | Lifted Valhall JM oracle for Mali-G77 `r32p1-jm` (`v32`, LLVM 9 LegacyPM/MFP hooks). |
| `ddk_mtk_r38p1-corat_compiler` | executable | `ddk_mtk_r38p1-corat_compiler` | Lifted Valhall CSF oracle for MediaTek Corat `r38p1` (`v38`). |
| `ddk_mtk_r44p1-nice{,_lava,_rothko}_compiler` | executable | `ddk_mtk_r44p1-nice*_compiler` | Lifted Valhall CSF oracles for `r44p1` OEM builds (`v44`). |
| `ddk_mtk_r49p1-dash{,_op5aa5l1}_compiler` | executable | `ddk_mtk_r49p1-dash*_compiler` | Lifted Valhall CSF oracles for `r49p1` OEM builds (`v49`). |
| `ddk_mtk-r54p1-X6871_compiler` | executable | `ddk_mtk-r54p1-X6871_compiler` | Lifted Valhall CSF oracle for MediaTek `r54p1` (`v54`). |
| `ddk_mtk_r32p1_bifrost-flare_compiler` | executable | `ddk_mtk_r32p1_bifrost-flare_compiler` | Isolated Bifrost JM oracle (`bifrost_oracle_runtime/`) for Flare `r32p1-bifrost` (`v32`, `bifrost_disasm_v32`). |
| `ddk_exynos_r38p1_bifrost-starlte_compiler` | executable | `ddk_exynos_r38p1_bifrost-starlte_compiler` | Isolated Bifrost JM oracle (`bifrost_oracle_runtime/`) for Exynos 9810 Mali-G72 `r38p1-bifrost` (`v38`, `bifrost_disasm_v38`). |
| `test_mali_trace`, `test_bifrost_disasm{,_v38}`, `test_ddk_profile_*` | CTest executables | — | 18 CTest unit & schema tests covering all 11 DDK profiles, Bifrost clause decoding, `cmpbe_chunks` v32–v55, PIC JT recovery, and `tools/bringup/` + `tools/seeds/`. |

### 1.2 CMake Variables & Options

| Variable | Default | Effect |
| --- | --- | --- |
| `MALI_ORACLE_FULL_CLOSURE` | `OFF` | When `ON`, lifts with `--closure-mode full`, defines `MALI_AOT_NO_JIT=1`, and omits `libmali_jit.so` (shipped release build). |
| `MALI_ORACLE_OPTIMIZED` | `OFF` | When `ON`, lifts with `--optimized` (`-O2`/`-O3` LLVM codegen) and compiles host runtime at `-O3`. |
| `MALI_AOT_LIFT_JOBS` | `4` | Parallel worker count (`MALI_AOT_JOBS` env) for `bionic2llvm --lift-so`. |
| `MALI_AOT_COMPILE_JOBS` | `8` | Parallel worker count (`-j`) for `bionic2llvm --compile-ll-dir`. |
| `LLVM21_LINK_LIBS` | auto | Explicit LLVM 21 shared/static libraries (skips `llvm-config-21` auto-detection). |
| `LLVM21_INC_DIR` | auto | Explicit LLVM 21 include directory. |
| `LLVM21_CONFIG` | auto | Path to `llvm-config-21` (e.g., `/usr/bin/llvm-config-21` in CI). |
| `VULKAN_INCLUDE_DIR` | auto | Path containing `vulkan/vulkan.h`. |
| `MALI_PRELIFTED_DIR` | unset | If it contains `r54p3_lifted.o`, reuses pre-lifted objects instead of running `bionic2llvm`. |
| `MALI_DDK_SO` / `MALI_LIBCPP_SO` | auto | Override paths to `ddk/libGLES_mali.so` and `ddk/libc++_shared.so`. |
| `MALI_<DDK_TAG>_SO` | auto | Override `.so` path for any specific DDK target (or set `MALI_AOT_<UPPER_TAG>_SO` in env). |

---

## 2. Compiled Binaries

### 2.1 `mali_r55p0_pass_runner`

Native x86-64 multi-layer pass oracle for `libMali-Gxx_r55p0-00rel0.so`.

| Flag | Argument | Default | Description |
| --- | --- | --- | --- |
| `--spirv` | `<shader.spv>` | *(required)* | Input SPIR-V binary. |
| `--stage` | `compute\|fragment\|vertex\|...` | `compute` | Shader stage. |
| `--core` | `<core name>` | `Mali-G615` | Target GPU core name. |
| `--emit` | `lir\|llvm-ir\|isa-ir\|isa-objc\|bisect\|all` | `all` | Dump layer selection. |
| `--pass` | `<pass name>` | *(empty)* | Filter to a single named pass. |
| `--lib` | `<path.so>` | auto | Explicit `libMali-Gxx_r55p0-00rel0.so` path (fallback env: `MALI_R55P0_SO`). |

### 2.2 `bionic2llvm`

AArch64-to-LLVM-IR lifter and x86-64 object compiler (`bionic2llvm/main.cpp`, `bionic2llvm/mali_llvm_passes.cpp`).

| Mode / Flag | Description |
| --- | --- |
| `--lift-so <libGLES_mali.so> <out_dir> [opts]` | Lift AArch64 DDK into `<out_dir>`. Supports `--closure-mode minimal\|full`, `--closure-depth N`, `--cmpbe-only`, `--bootstrap-seeds <file>`, `--seed-file <file>`, `--optimized`, `--emit-ll-only`, `-j N`, `--[no-]instrument-calls`. |
| `--lift-libcpp <libc++_shared.so> <out_dir> [opts]` | Lift `libc++_shared.so` at image base `0x500000000`. |
| `--compile-ll-dir <manifest.txt> <out.o> [-j N]` | Compile `.ll` chunk manifest into a single relocatable object via `ld -r`. |
| `--verify-jtables <libGLES_mali.so> [opts]` | Verify PIC jump-table recovery (tracks `MOV`/`ADD #0` index-register copies and stops on unrelated GPR writes). Exit `0` = all resolved, `2` = unresolved PIC JTs found. |
| `--dump-fn <so> <rva_hex> [--asm-only\|--ir-only\|--opt]` | Disassemble and/or lift a single guest function. |
| `--compile-ir <in.ll> <out.o> [-O0\|-O1\|-O2\|-O3] [--target-triple T]` | Compile a single LLVM IR module to an object file. |
| `--jit-fn <so> <rva_hex> <cache_dir>` | Single-subgraph JIT compilation entry point. |

### 2.3 Valhall DDK Compilers (`ddk_*_compiler` via `oracle_runtime/panthor_r54p3_oracle.cpp`)

Applies to `ddk_google_r54p3_compiler`, `ddk_mtk_r32p1_jm-ares_compiler`, `ddk_mtk_r38p1-corat_compiler`, `ddk_mtk_r44p1-nice{,_lava,_rothko}_compiler`, `ddk_mtk_r49p1-dash{,_op5aa5l1}_compiler`, and `ddk_mtk-r54p1-X6871_compiler`.

| Flag | Argument | Default | Description |
| --- | --- | --- | --- |
| `--spirv` / positional | `<shader.spv>` | *(required)* | Input SPIR-V binary. |
| `--stage` | `vertex\|fragment\|compute\|geometry\|tess_ctrl\|tess_eval` | `fragment` | Shader stage. |
| `--core` | `Mali-G77\|G78\|G57\|G710\|G615\|G715\|G720` | profile `default_gpu_id` | Override target Mali GPU product ID (`0x110001` default on `mtk_r32p1_jm-ares`). |
| `--emit` | `lir\|llvm-ir\|isa-ir\|isa-objc\|bisect\|all` | `isa-objc` | Pass-hook / disassembly dump mode. Supports LIR (`kind=0`), NewPM (`2/3`), MFP (`4`), and LLVM 9/11 LegacyPM (`5`). |
| `--pass` | `<pass name>` | *(empty)* | Filter pass-hook dump to a specific pass. |
| `--mbs2` | — | off | Print deserialized MBS2 C struct (version-matched via `-DCMPBE_CHUNKS_VERSION`). |
| `--dump-mbs2` | `<out.mbs2>` | — | Write raw MBS2 output blob to a file. |

### 2.4 Isolated Bifrost JM Compilers (`ddk_*_bifrost_compiler` via `bifrost_oracle_runtime/bifrost_oracle.cpp`)

Applies to `ddk_mtk_r32p1_bifrost-flare_compiler` (`v32`, default GPU ID `0x120100`) and `ddk_exynos_r38p1_bifrost-starlte_compiler` (`v38`, Mali-G72 default GPU ID `0x0e0001`). Accepts the same flags as §2.3, with Bifrost-specific target cores and 128-bit clause disassembly (`bifrost_disasm.c`):

| Flag | Argument | Default | Description |
| --- | --- | --- | --- |
| `--core` | `Mali-G76\|Mali-G52\|Mali-G72\|Mali-G51\|Mali-G31\|Mali-G71` | profile `default_gpu_id` | Bifrost JM GPU ID mapping (`Mali-G76/G52=0x120100`, `Mali-G72=0x0e0001`, `Mali-G51=0x070900`, `Mali-G31=0x070930`, `Mali-G71=0x060000`). |

```sh
# Compile a compute shader with the isolated Exynos 9810 Mali-G72 Bifrost oracle
./build-release/ddk_exynos_r38p1_bifrost-starlte_compiler \
  --spirv corpus_synth_probes/cs_fadd_imm.spv --stage compute --core Mali-G72
```

---

## 3. Bringup, Seed & Codegen CLI Tools (Python)

### 3.1 `tools/bringup/` — Automated Multi-DDK Onboarding

| Script | Usage | Purpose |
| --- | --- | --- |
| `ddk_audit.py` | `python3 tools/bringup/ddk_audit.py [--json] [--allow-elf32] ddk/libGLES_mali*.so` | Preflight gate across all DDKs: checks ELF64 integrity, relocations (`RELR`/`APS2`), all 11 `cmpbe_v2` ABI offsets/RVAs, MBS2 schema version, default GPU ID, and pass hook counts. Gracefully inspects ELF32 ARM32 binaries. |
| `ddk_probe.py` | `python3 tools/bringup/ddk_probe.py [--json] [--emit-profile TAG] <so>` | Recovers build-id, `.text`/`.bss`, `cmpbe` ctx offsets (incl. `LDP [x29]` & spilled `ctx`), internal mempool/MBS2 RVAs (direct `BL` + GOT `ADRP+LDR`), `default_gpu_id` (tail `B` + wrapper `BL`), and MBS2 version. |
| `pass_recover.py` | `python3 tools/bringup/pass_recover.py [--json] [--emit-cpp TAG] <so>` | Recovers LIR (`0`), NewPM (`2/3`), MFP (`4`, auto-detecting LLVM 9/11 `+0x80` vs LLVM 14+ `+0x88`), and LLVM 9/11 LegacyPM (`5`, `+0x78`). |
| `gen_ddk_artifacts.py` | `python3 tools/bringup/gen_ddk_artifacts.py [--runtime valhall\|bifrost] [--out-dir DIR] <so> <tag>` | Generates synchronized `pass_hooks_<tag>.inc`, `bootstrap_seeds_<tag>.txt`, and `ddk_profile_<tag>.cpp`. |
| `ddk_diff.py` | `python3 tools/bringup/ddk_diff.py <so1> <so2> [...]` | Side-by-side ABI/pass comparison flagging shifts (`[DIFF]`). |

### 3.2 `tools/seeds/cli.py` — Reachability Closure Seed Generator

```sh
python3 tools/seeds/cli.py emit-seeds \
  --so ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so \
  --max-funcs 9500 --prune-debug \
  --bootstrap-seeds bifrost_oracle_runtime/profiles/bootstrap_seeds_exynos_r38p1_bifrost-starlte.txt \
  --out bifrost_oracle_runtime/profiles/aot_seeds_exynos_r38p1_bifrost-starlte.txt \
  --tag exynos_r38p1_bifrost-starlte
```

### 3.3 `scripts/gen_cmpbe_chunks.py` — Versioned MBS2 Header Generator

```sh
# Regenerate generated/cmpbe_chunks/cmpbe_chunks_r{32p1,38p1,44p1,49p1,54p1,55p0}.h + umbrella cmpbe_chunks.h
python3 scripts/gen_cmpbe_chunks.py

# Verify zero drift in CI / CTest
python3 scripts/gen_cmpbe_chunks.py --check
```

---

## 4. Quick Reference — Runtime Environment Variables

| Variable | Binary(ies) | Purpose |
| --- | --- | --- |
| `MALI_R55P0_SO` | `mali_r55p0_pass_runner` | Path to `libMali-Gxx_r55p0-00rel0.so`. |
| `MALI_AOT_JOBS` | `bionic2llvm` | Parallel worker threads during `--lift-so` / `--compile-ll-dir`. |
| `MALI_AOT_CHUNK_MB` | `bionic2llvm` | Max `.ll` chunk size in MB (default `40`). |
| `MALI_AOT_KEEP_LL` | `bionic2llvm` | `1` retains intermediate `.ll` files and manifest. |
| `MALI_AOT_INSTRUMENT_CALLS` | `bionic2llvm`, `libmali_jit` | `0`/`false` disables call instrumentation. |
| `MALI_AOT_CLOSURE_MODE` / `MALI_AOT_FULL_CLOSURE` | `bionic2llvm` | Override closure mode (`minimal` / `full`). |
| `MALI_AOT_CLOSURE_DEPTH` / `MALI_AOT_SEED_FILE` / `MALI_AOT_SEED_DEPTH` | `bionic2llvm` | Override BFS closure depth and seed profile. |
| `MALI_AOT_FULL_O2` / `MALI_AOT_JIT_O1` | `bionic2llvm`, `libmali_jit` | Control LLVM optimization level (`default<O2>` vs O1 fast-JIT). |
| `MALI_DDK_LIB` / `MALI_AOT_DRIVER_SO` | Valhall & Bifrost oracles | Path to guest `libGLES_mali*.so`. |
| `MALI_AOT_LIBCPP_SO` | Valhall & Bifrost oracles | Path to guest `libc++_shared.so`. |
| `MALI_AOT_<UPPER_TAG>_SO` | CMake configure | Per-DDK driver `.so` override (e.g., `MALI_AOT_EXYNOS9810_R38P1_BIFROST_SO`). |
| `MALI_AOT_SKIP_INIT_ARRAY` / `MALI_AOT_INIT_ARRAY_LIMIT` / `MALI_AOT_TRACE_INIT_ARRAY` | oracles | Control guest `DT_INIT_ARRAY` constructor execution. |
| `MALI_AOT_ICD_LOG` | oracles, `libmali_jit` | Non-`0` enables `[MALI_AOT_ICD]` load/relocation/init logging. |
| `MALI_AOT_DISABLE_JIT` | oracles (non-full-closure) | Non-`0` disables `libmali_jit.so` fallback at runtime. |
| `MALI_AOT_JIT_LIB` / `MALI_AOT_JIT_CACHE` / `MALI_AOT_JIT_BATCH_MAX` / `MALI_AOT_JIT_SINGLE` / `MALI_AOT_JIT_DEPTH` / `MALI_AOT_JIT_PROFILE` / `MALI_AOT_JIT_LOG` / `MALI_AOT_AUTO_UPDATE_SEEDS` | oracles, `libmali_jit` | Runtime fallback JIT tuning and seed auto-updating (unused when compiled with `MALI_AOT_NO_JIT=1`). |
| `MALI_AOT_TRAP_UNHANDLED_PLT` / `MALI_PLT_PROFILE` | oracles | Abort on unhandled PLT entry / record PLT call counts. |
| `MALI_PROP_<NAME>` | oracles | Override guest Android `system_property_get` (dots/dashes → `_`). |
| `AOT_SO_DEBUG_FLAGS` / `AOT_SO_TRACE_CALLS` / `AOT_SO_PROFILE_CALLS` / `AOT_SO_PROFILE_TOP_N` / `AOT_SO_RING` / `AOT_SO_TRACE_BB` | oracles | Call stackframe tracing, profiling, ring buffer, and basic-block tracing. |

---

## 5. `diff_runner` & GitHub Actions Workflows

- **`diff_runner/`**: Standalone CMake project (`aot_unit_runner` + `qemu_unit_harness` + `diff_runner.py`) for single-function x86-64 AOT vs. `qemu-aarch64-static` differential testing (`--so`, `--rva`, `--reg`, `--mem`, `--watch`, `--fuzz`).
- **`.github/workflows/ddk-multi-compiler-bookworm-optimized.yml`**: Manual `workflow_dispatch` Debian Bookworm workflow that downloads `ddk_full.tar.xz` from GitHub Releases and builds optimized, JIT-free, full-closure (`-DMALI_ORACLE_OPTIMIZED=ON -DMALI_ORACLE_FULL_CLOSURE=ON`) binaries and static archives for any selected subset of DDK variants.