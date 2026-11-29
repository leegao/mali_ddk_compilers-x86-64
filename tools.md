# tools.md — Binaries, Build Rules, Flags & Environment Variables

This document comprehensively describes every binary and library built by this
project (`oracles/`), every CMake build rule/target that can be produced, and
for each executable **every command-line flag and every runtime environment
variable** (read via `getenv`) with what it does and worked examples.

The project is a Valhall/r54p3 (Mali) compiler **oracle** toolchain. It lifts
the AArch64 Android `libGLES_mali.so` (and `libc++_shared.so`) into x86-64
native code, and provides differential pass-by-pass oracles for the Mali
compiler.

---

## 1. Build System (CMake)

Top-level file: `CMakeLists.txt`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j "$(nproc)"
```

### 1.1 Targets / build rules

| Target                   | Type           | Produced artifact                      | Notes                                                                                                                                               |
| ------------------------ | -------------- | -------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------- |
| `valhall_disasm`         | STATIC library | `libvalhall_disasm.a`                  | Common Valhall disassembler (`disassemble.c`). Built with `-Wall -O2 -fPIC`.                                                                        |
| `mali_r55p0_pass_runner` | executable     | `mali_r55p0_pass_runner`               | r55p0 x86-64 multi-layer pass oracle. Links `valhall_disasm`, `${CMAKE_DL_LIBS}`, `pthread`. **Always built.**                                      |
| `bionic2llvm`            | executable     | `bionic2llvm`                          | AArch64→LLVM-IR & native-object lifter. **Only built when LLVM 21 is found** (`LLVM21_LINK_LIBS`). C++20, `-O2 -fPIC`.                              |
| `mali_jit`               | SHARED library | `libmali_jit.so`                       | Runtime fallback JIT. Same sources as `bionic2llvm` minus `main.cpp`. **Only when LLVM 21 found.** Links `-Wl,-Bsymbolic -Wl,-Bsymbolic-functions`. |
| `r54p3_lift_cmpbe`       | custom target  | `r54p3_lifted.o` + `.inc` files        | Lifts r54p3 cmpbe closure from `libGLES_mali.so` via `bionic2llvm`.                                                                                 |
| `r54p3_lift_libcpp`      | custom target  | `r54p3_libcpp_lifted.o` + `.inc` files | Lifts `libc++_shared.so` PLT/exports. Only when `libc++_shared.so` found.                                                                           |
| `ddk_google_r54p3_compiler`   | executable     | `ddk_google_r54p3_compiler`                 | Embedded AOT cmpbe + MBS2 oracle. **Only when LLVM 21 found.** Links `valhall_disasm z atomic ${CMAKE_DL_LIBS} pthread m`. `ENABLE_EXPORTS ON`.     |

`install(TARGETS mali_r55p0_pass_runner DESTINATION bin)` is the only install rule.

### 1.2 CMake variables / options

| Variable | Effect |
|----------|--------|
| `LLVM21_LINK_LIBS` | If set, skips LLVM auto-detection and uses this value as the link libs. |
| `LLVM_DIR` | CMake package dir for `find_package(LLVM CONFIG)`. Auto-derived from `llvm-config-21 --cmakedir` if unset. |
| `LLVM21_CONFIG` | Path to `llvm-config-21` (used by CI: `-DLLVM21_CONFIG=/usr/bin/llvm-config-21`). |
| `MALI_PRELIFTED_DIR` | If it contains `r54p3_lifted.o`, uses that pre-lifted object instead of running the lifter. |
| `MALI_DDK_SO` | Absolute path to `libGLES_mali.so`. If unset, searched in several default locations (see below). |
| `MALI_LIBCPP_SO` | Absolute path to `libc++_shared.so`. |
| `MALI_DDK_LIB` (env) | Fallback for `MALI_DDK_SO` at configure time. |
| `MALI_AOT_LIBCPP_SO` (env) | Fallback for `MALI_LIBCPP_SO` at configure time. |

**`libGLES_mali.so` search order** (when `MALI_DDK_SO` unset): `$MALI_DDK_LIB`,
`oracles/libGLES_mali.so`, `oracles/ddk/libGLES_mali.so`,
`<top>/libGLES_mali.so`, `<top>/ddk/libGLES_mali.so`. If none found, configure
fails with `FATAL_ERROR`.

**`libc++_shared.so` search order**: `$MALI_AOT_LIBCPP_SO`,
`oracles/ddk/libc++_shared.so`, `oracles/libc++_shared.so`.

### 1.3 Build-time environment variables (read by CMake custom commands)

The `r54p3_lift_cmpbe` / `r54p3_lift_libcpp` custom commands invoke
`bionic2llvm` with `MALI_AOT_JOBS=4` and `-j 16`:

```sh
cmake -E env MALI_AOT_JOBS=4 \
  bionic2llvm --lift-so <libGLES_mali.so> <aot_gen> \
    --closure-mode minimal --closure-depth 2 \
    --seed-file aot_seeds.txt --hook-Vulkan-calls --emit-ll-only
bionic2llvm --compile-ll-dir <aot_gen>/aot_ll_manifest.txt r54p3_lifted.o -j 16
```

---

## 2. Binaries

### 2.1 `mali_r55p0_pass_runner`

**Source:** `mali_r55p0_pass_runner.cpp`
**Purpose:** x86-64 multi-layer, pass-by-pass differential & bisection oracle
for `libMali-Gxx_r55p0-00rel0.so`. It `dlopen`s the driver, installs hooks on
the CMPBE LIR passes, NewPM passes, MachineFunctionPasses and the
`cmpbe_v2_compile_multiple_shaders` GOT slot, then compiles a SPIR-V shader and
dumps IR at each layer.

#### Flags

| Flag | Argument | Default | Description |
|------|----------|---------|-------------|
| `--spirv` | `<shader.spv>` | *(required)* | Path to the input SPIR-V binary. |
| `--stage` | `compute\|fragment\|vertex\|...` | `compute` | Shader stage passed to `malioc_compile` (`shader_type`). |
| `--core` | `<core name>` | `Mali-G615` | GPU core name (`core_name`). |
| `--emit` | `lir\|llvm-ir\|isa-ir\|isa-objc\|bisect\|all` | `all` | Which dump layer(s) to emit. |
| `--pass` | `<pass name>` | *(empty)* | Filter to a single named pass (`g_filter_pass`). |
| `--lib` | `<path to .so>` | auto | Explicit path to `libMali-Gxx_r55p0-00rel0.so`. |

`--emit` modes:
- `lir` — all 38 CMPBE Early/Late LIR pass executions (BB/Node/Opcode counts + lir2llvm entry IR).
- `llvm-ir` — key NewPM passes + Legacy FunctionPass/ModulePass IR dumps.
- `isa-ir` — 22 Valhall MachineFunctionPass MIR dumps (DAGToDAGISel → Finalize).
- `isa-objc` — MBS2 C-struct deserialization + Valhall ISA disassembly.
- `bisect` — compact 4-layer pass-by-pass bisection trace.
- `all` — full end-to-end multi-layer dump.

#### Environment variables

| Variable | Effect |
|----------|--------|
| `MALI_R55P0_SO` | Path to `libMali-Gxx_r55p0-00rel0.so` when `--lib` not given. Checked after the explicit `--lib` path. |

#### Worked examples

```sh
# Full dump of a compute shader
./mali_r55p0_pass_runner --spirv nop.spv --stage compute --emit all

# Only the LIR layer, fragment stage, specific core
./mali_r55p0_pass_runner --spirv bcn_bc7.spv --stage fragment \
    --core Mali-G615 --emit lir

# Bisect trace, single pass filter, explicit driver
MALI_R55P0_SO=/path/libMali-Gxx_r55p0-00rel0.so \
  ./mali_r55p0_pass_runner --spirv etc2_astc_enc.spv \
    --emit bisect --pass SomePassName
```

---

### 2.2 `bionic2llvm`

**Source:** `bionic2llvm/main.cpp` + `bionic2llvm/mali_llvm_passes.cpp` (+ `llvm_backend.cpp`, `passes.cpp`, `aarch64/aarch64_lifter.cpp`, `lowering/*.cpp`).
**Purpose:** AArch64→LLVM-IR lifter and native x86-64 object compiler for
Android Bionic `libGLES_mali.so` / `libc++_shared.so`. Dispatches to
`mali_llvm_passes_main` for most modes.

`main.cpp` dispatch: if `argv[1]` is one of `--lift-so`, `--lift-libcpp`,
`--compile-ll-dir`, `--jit-fn`, `--dump-fn` (argc≥4), or `--verify-jtables`
(argc≥3), or a non-flag first arg (argc≥3), it forwards to
`mali_llvm_passes_main`. `--compile-ir` is handled directly in `main.cpp`.

#### Modes & flags

##### `--lift-so <libGLES_mali.so> <out_dir> [opts]`
Full 6-pass pipeline from a 64-bit `libGLES_mali.so`. Image base `0x400000000`, prefix `aot`.

| Flag | Argument | Description |
|------|----------|-------------|
| `--closure-mode` | `minimal\|full` (also `--closure-mode=…`) | Call-graph closure mode. |
| `--closure-depth` | `<int>` (also `--closure-depth=…`) | Closure BFS depth. |
| `--seed-file` | `<file>` (also `--seed-file=…`) | Incremental seed profile (RVAs). |
| `--instrument-calls` / `--record-stackframes` / `--profile-functions` / `--debug-trace` | — | Force `instrumentCalls = true`. |
| `--no-instrument-calls` / `--no-record-stackframes` / `--no-profile-functions` | — | Force `instrumentCalls = false`. |
| `--emit-ll-only` | — | Emit `.ll` chunks + `<prefix>_ll_manifest.txt` instead of objects. |
| `-j N` / `--jobs N` / `--jobs=N` / `-jN` | `<int>` | Parallel worker count. |
| `--hook-Vulkan-calls` | — | Accepted for compatibility; **not parsed** (no-op). |
| `--verify-jtables` | — | Accepted; not parsed in this mode (handled as its own mode). |

Outputs in `<out_dir>`: `r54p3_aot_closure_rvas.txt`, `aot_fde_table.inc`,
`aot_globals.inc`, `r54p3_plt_imports.inc`, chunk `.ll`/`.o` files, and
`r54p3_lifted.o` (or `aot_ll_manifest.txt` with `--emit-ll-only`).

##### `--lift-libcpp <libc++_shared.so> <out_dir> [opts]`
Same pipeline for `libc++_shared.so`. Image base `0x500000000`, prefix `libcpp`,
`seed_all_dynsyms = true`. Accepts the same closure/seed/instrument/jobs flags.
Outputs `r54p3_libcpp_plt_imports.inc`, `r54p3_libcpp_exports.inc`,
`r54p3_libcpp_lifted.o`.

##### `--dump-fn <libGLES_mali.so> <rva_hex> [opts]`
Disassemble + lift a single function.

| Flag | Description |
|------|-------------|
| `--asm-only` | Print only the guest disassembly (no lifted IR). |
| `--ir-only` | Print only lifted IR (no guest disassembly). |
| `--opt` | Run the lowering+codegen pipeline and print optimized `.ll`. |

`<rva>` is parsed as hex. If `rva >= 0x500000000` it is treated as a libcpp RVA
(base subtracted, prefix `libcpp`); if `>= 0x400000000`, base subtracted.

##### `--verify-jtables <libGLES_mali.so> [opts]`
Scan the closure for unresolved PIC jump tables.

| Flag | Argument | Description |
|------|----------|-------------|
| `--closure-mode` | `minimal\|full` | Closure mode (default `minimal`). |
| `--closure-depth` | `<int>` | Closure depth (default `2`). |
| `--seed-file` | `<file>` | Seed profile. |

Exit code `0` = all resolved, `2` = unresolved PIC JTs found.

##### `--compile-ll-dir <manifest.txt> <out.o> [opts]`
Compile a manifest of `.ll` chunks into one relocatable object via `ld -r`.

| Flag | Argument | Description |
|------|----------|-------------|
| `-j N` / `--jobs N` / `-jN` | `<int>` | Parallel compile jobs. |

##### `--compile-ir <in.ll> <out.o> [opts]` (handled in `main.cpp`)

| Flag | Argument | Description |
|------|----------|-------------|
| `-O0` | — | Optimization pipeline `mem2reg`. |
| `-O1` | — | `default<O1>`. |
| `-O2` / `-O3` | — | `default<O2>` (default). |
| `--target-triple` | `<triple>` | Target triple (default host triple). |

##### `<in.ll> <out.o|out.ll> [opts]` (Mode 2, handled in `mali_llvm_passes_main`)

| Flag | Description |
|------|-------------|
| `--emit-llvm` | Emit lowered LLVM IR text instead of an object. |
| `--no-o2` | Skip the optimization pipeline. |

##### `--jit-fn <libGLES_mali.so> <rva_hex> <out_cache_dir>`
Single-function/subgraph JIT compile (used by the runtime fallback JIT). Initializes
a JIT session and compiles the subgraph rooted at `<rva>`.

#### Environment variables (read via `getenv`)

| Variable | Read in | Effect |
|----------|---------|--------|
| `MALI_AOT_JOBS` | lift / compile-ll-dir | Default parallel jobs (min 1). |
| `MALI_AOT_CHUNK_MB` | lift | Chunk size limit in MB (default `40`). |
| `MALI_AOT_KEEP_LL` | lift / compile-ll-dir | `1` keeps intermediate `.ll` files (and manifest). |
| `MALI_AOT_INSTRUMENT_CALLS` | lift / JIT | `0`/`false` disables call instrumentation. |
| `HORIZON2LLVM_INSTRUMENT_CALLS` | lift | `0`/`false` disables call instrumentation. |
| `MALI_AOT_CLOSURE_MODE` | computeClosure | Overrides closure mode (`minimal`/`full`). |
| `MALI_AOT_FULL_CLOSURE` | computeClosure | `1`→full, `0`→minimal (used if `MALI_AOT_CLOSURE_MODE` unset). |
| `MALI_AOT_CLOSURE_DEPTH` | computeClosure | Overrides closure depth. |
| `MALI_AOT_SEED_FILE` | computeClosure | Seed file if `--seed-file` not given. |
| `MALI_AOT_SEED_DEPTH` | computeClosure | Extra seed expansion depth. |
| `MALI_AOT_FULL_O2` | codegen | `1` uses `default<O2>` + `LLVMCodeGenLevelAggressive`. |
| `MALI_AOT_JIT_O1` | codegen | `1` forces O1 pipelines even in fast-JIT mode. |
| `MALI_AOT_JIT_NO_CACHE` | JIT compile | `1` disables persistent `.so` cache reuse. |
| `MALI_AOT_JIT_SPATIAL` | JIT compile | `1` coalesces immediate neighbor functions. |
| `MALI_AOT_JIT_VERBOSE` | JIT compile | Non-`0` enables verbose JIT logging. |
| `MALI_AOT_JIT_KEEP_OBJ` | JIT compile | `1` keeps per-slice `.o` files. |
| `MALI_AOT_JIT_LOG` | JIT compile | Non-`0` logs each compiled batch. |
| `MALI_AOT_ICD_LOG` | JIT compile | Non-`0` also enables batch logging. |

#### Worked examples

```sh
# Lift libGLES_mali.so closure (minimal, depth 2), 8 jobs, keep .ll
MALI_AOT_JOBS=8 MALI_AOT_KEEP_LL=1 \
  ./bionic2llvm --lift-so ddk/libGLES_mali.so build/aot_gen \
    --closure-mode minimal --closure-depth 2 --seed-file aot_seeds.txt

# Emit .ll only (frontend + middle-end), then compile separately
./bionic2llvm --lift-so ddk/libGLES_mali.so build/aot_gen --emit-ll-only
./bionic2llvm --compile-ll-dir build/aot_gen/aot_ll_manifest.txt build/r54p3_lifted.o -j 16

# Dump a single function (asm + IR), then optimized IR
./bionic2llvm --dump-fn ddk/libGLES_mali.so 0x1cada0
./bionic2llvm --dump-fn ddk/libGLES_mali.so 0x1cada0 --opt

# Verify jump tables across the closure
./bionic2llvm --verify-jtables ddk/libGLES_mali.so --closure-mode full --closure-depth 2

# Compile a single .ll to an object at O2 for a specific triple
./bionic2llvm --compile-ir chunk.ll chunk.o -O2 --target-triple x86_64-pc-linux-gnu

# Mode 2: lower+codegen an existing .ll, emitting optimized IR text
./bionic2llvm in.ll out.ll --emit-llvm
```

---

### 2.3 `ddk_google_r54p3_compiler`

**Source:** `oracle_runtime/panthor_r54p3_oracle.cpp` (+ `mali_icd_internal.cpp`,
`mali_plt_dispatch.cpp`, `host_dispatcher.cpp`, generated forwarders/thunks,
`r54p3_lifted.o`, optional `r54p3_libcpp_lifted.o`).
**Purpose:** Embedded AOT cmpbe + MBS2 oracle. Loads the lifted r54p3 code and
`libGLES_mali.so`/`libc++_shared.so`, runs the AOT compile path on a SPIR-V
shader, deserializes the MBS2 struct, and disassembles the Valhall ISA.

#### Flags

| Flag | Argument | Default | Description |
|------|----------|---------|-------------|
| `--spirv` | `<shader.spv>` | *(required)* | Input SPIR-V binary. |
| *(positional)* | `<shader.spv>` | — | A bare non-flag arg is treated as the SPIR-V path. |
| `--stage` | `vertex\|fragment\|compute\|...` | `fragment` | Shader stage. |
| `--mbs2` | — | off | Print the deserialized MBS2 C struct. |
| `--dump-mbs2` | `<out.mbs2>` | — | Write the raw MBS2 execution context to a file. |

#### Environment variables (read via `getenv`)

**Driver / library resolution**

| Variable | Effect |
|----------|--------|
| `MALI_DDK_LIB` | Path to `libGLES_mali.so` (candidate after `./libGLES_mali.so`, `./ddk/libGLES_mali.so`). |
| `MALI_AOT_DRIVER_SO` | Alternate path to the driver `.so`. |
| `MALI_AOT_LIBCPP_SO` | Path to `libc++_shared.so` (first candidate). |
| `MALI0_EMU_BACKEND_LIB` | Custom Vulkan backend ICD for the host SPIR-V executor (defaults to `libvulkan_lvp.so`). |

**AOT / init**

| Variable | Effect |
|----------|--------|
| `MALI_AOT_SKIP_INIT_ARRAY` | Non-`0` skips the lifted Bionic `DT_INIT_ARRAY` constructors. |
| `MALI_AOT_INIT_ARRAY_LIMIT` | Cap the number of init-array entries executed. |
| `MALI_AOT_TRACE_INIT_ARRAY` | If set, traces init-array execution. |
| `MALI_AOT_ICD_LOG` | Non-`0` enables `[MALI_AOT_ICD]` logging (load, GLOB_DAT, init-array summary). |

**Runtime fallback JIT**

| Variable | Effect |
|----------|--------|
| `MALI_AOT_DISABLE_JIT` | Non-`0` disables loading `libmali_jit.so`. |
| `MALI_AOT_JIT_LIB` | Explicit path to `libmali_jit.so` (first candidate). |
| `MALI_AOT_JIT_CACHE` | JIT cache dir (default `.mali_jit_cache`). |
| `MALI_AOT_JIT_BATCH_MAX` | Max functions per JIT batch (default `128`). |
| `MALI_AOT_JIT_SINGLE` | Non-`0` forces batch size 1 (unless `BATCH_MAX` set). |
| `MALI_AOT_JIT_DEPTH` | JIT subgraph depth (default `3`, or `0` when batch=1). |
| `MALI_AOT_JIT_PROFILE` | Profile output path (default `unhandled_jit.txt`). |
| `MALI_AOT_AUTO_UPDATE_SEEDS` | `0` disables merging executed funcs into `aot_seeds.txt`. |
| `MALI_AOT_JIT_LOG` | Non-`0` logs JIT hits and the summary. |

**PLT dispatch**

| Variable | Effect |
|----------|--------|
| `MALI_AOT_TRAP_UNHANDLED_PLT` | `1` aborts on the first unhandled PLT entry (and logs every occurrence). |
| `MALI_PLT_PROFILE` | `1` records PLT call counts. |

**Guest property shim** — `MALI_PROP_<NAME>` (dots/dashes → `_`): overrides the
value returned by the guest `system_property_get` for property `<NAME>`.

**Profiler / tracer** (`aot_so_profiler.hpp`, read once at load)

| Variable                                                                                                          | Effect                                                                            |
| ----------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------- |
| `AOT_SO_DEBUG_FLAGS` / `MALI_SO_DEBUG_FLAGS`                                                                      | Bitmask (`& 0x7`): bit0 record stackframes, bit1 trace calls, bit2 profile calls. |
| `AOT_SO_STACK_TRACE`, `AOT_SO_RECORD_STACKFRAMES`, `MALI_SO_RECORD_STACKFRAMES`, `MALI_LIFTED_RECORD_STACKFRAMES` | Enable stackframe recording.                                                      |
| `AOT_SO_TRACE_CALLS`, `MALI_SO_TRACE_CALLS`, `MALI_LIFTED_TRACE_CALLS`                                            | Trace function calls (implies stackframes).                                       |
| `AOT_SO_PROFILE_CALLS`, `MALI_SO_PROFILE_CALLS`, `MALI_LIFTED_PROFILE_CALLS`                                      | Profile calls (implies stackframes).                                              |
| `AOT_SO_PROFILE_TOP_N` / `MALI_SO_PROFILE_TOP_N`                                                                  | Set profile top-N (implies record+profile).                                       |
| `MALI_SO_TRACE_STD` / `AOT_SO_TRACE_STD`                                                                          | Do not suppress `std::__1` frames in traces.                                      |
| `AOT_SO_RING` / `MALI_SO_RING`                                                                                    | Enable the 8192-entry call ring buffer.                                           |
| `AOT_SO_NO_RING` / `MALI_SO_NO_RING`                                                                              | Disable the ring buffer.                                                          |
| `AOT_SO_TRACE_BB` / `MALI_SO_TRACE_BB`                                                                            | Basic-block trace: `all`/`*` or comma/space-separated hex RVAs/VAs.               |
| `AOT_SO_TRACE_BB_DUMP_EXIT`                                                                                       | Dump the BB ring at exit.                                                         |

#### Worked examples

```sh
# Basic: compile a compute shader and disassemble the Valhall ISA
./ddk_google_r54p3_compiler --spirv nop.spv --stage compute

# Dump the MBS2 struct and write the raw MBS2 context
./ddk_google_r54p3_compiler --spirv bcn_bc7.spv --stage fragment \
    --mbs2 --dump-mbs2 out.mbs2

# AOT only (no JIT), verbose ICD logging, trace init array
MALI_AOT_DISABLE_JIT=1 MALI_AOT_ICD_LOG=1 MALI_AOT_TRACE_INIT_ARRAY=1 \
  ./ddk_google_r54p3_compiler --spirv etc2_astc_enc.spv --stage compute

# Single-function JIT batches with a custom cache dir and profile path
MALI_AOT_JIT_SINGLE=1 MALI_AOT_JIT_CACHE=/tmp/jitcache \
MALI_AOT_JIT_PROFILE=/tmp/unhandled.txt MALI_AOT_JIT_LOG=1 \
  ./ddk_google_r54p3_compiler --spirv nop.spv --stage compute

# Trace calls + profile, top-10, ring buffer, abort on unhandled PLT
AOT_SO_TRACE_CALLS=1 AOT_SO_PROFILE_TOP_N=10 AOT_SO_RING=1 \
MALI_AOT_TRAP_UNHANDLED_PLT=1 \
  ./ddk_google_r54p3_compiler --spirv nop.spv --stage compute

# Override a guest system property
MALI_PROP_ro_hardware_platform=Orin \
  ./ddk_google_r54p3_compiler --spirv nop.spv --stage compute
```

---

### 2.4 `libmali_jit.so` (shared library, `mali_jit` target)

**Sources:** `bionic2llvm/*` (no `main.cpp`).
**Purpose:** Runtime fallback JIT loaded by `ddk_google_r54p3_compiler` via `dlopen`.
Exports a C ABI used by `mali_icd_internal.cpp`:

| Exported symbol | Signature | Description |
|-----------------|-----------|-------------|
| `mali_jit_init_session` | `int(const char* so_path, const char* cache_dir)` | Load+prepare the ELF image, set up PLT map, validate cache stamp. |
| `mali_jit_find_func_start` | `uint64_t(uint64_t rva)` | Resolve a function start RVA. |
| `mali_jit_get_func_info` | `int(uint64_t rva, const char** name, uint32_t* size)` | Query function name/size. |
| `mali_jit_compile_subgraph` | `int(root_rva, max_batch_funcs, max_depth, query_cb, on_compiled_cb, user)` | Lift+compile a subgraph into a cached `.so` and register symbols. |

It reads the same `MALI_AOT_*` JIT environment variables listed in §2.2
(`MALI_AOT_JIT_NO_CACHE`, `MALI_AOT_JIT_SPATIAL`, `MALI_AOT_JIT_VERBOSE`,
`MALI_AOT_JIT_KEEP_OBJ`, `MALI_AOT_JIT_LOG`, `MALI_AOT_ICD_LOG`,
`MALI_AOT_INSTRUMENT_CALLS`, `MALI_AOT_FULL_O2`, `MALI_AOT_JIT_O1`).

The cache directory defaults to `build-x86-64/jit_cache` (when called directly)
or `.mali_jit_cache` (when loaded by the oracle). The cache is invalidated when
`build-x86-64/r54p3_lifted.o.stamp` (or the `.so` size+mtime) changes.

---

### 2.5 `libvalhall_disasm.a` (static library, `valhall_disasm` target)

**Source:** `disassemble.c` (+ `disassemble.h`, `cmpbe_chunks.h`).
**Purpose:** Valhall ISA disassembler used by both `mali_r55p0_pass_runner` and
`ddk_google_r54p3_compiler`. Exposes:

```c
void va_disasm_instr(FILE *fp, uint64_t instr, const cmpbe_chunk_CMMN *ctx,
                     unsigned instr_idx, const uint32_t *first_def_idx);
void disassemble_valhall(FILE *fp, const void *code, size_t size,
                         bool verbose, const cmpbe_chunk_CMMN *ctx);
```

This is a library, not a standalone executable — it has no flags or env vars of
its own.

---

## 3. Build Rules (custom targets) in detail

### 3.1 `r54p3_lift_cmpbe`

Runs only when `MALI_PRELIFTED_DIR/r54p3_lifted.o` is **not** provided.
Produces, in `<build>/aot_gen/`:

- `r54p3_lifted.o` — the lifted cmpbe closure object.
- `aot_fde_table.inc`, `aot_globals.inc`, `r54p3_plt_imports.inc`.

Commands (see §1.3). Depends on `bionic2llvm` and `aot_seeds.txt`.

### 3.2 `r54p3_lift_libcpp`

Runs only when `libc++_shared.so` is found and `MALI_PRELIFTED_DIR` is not set.
Produces:

- `r54p3_libcpp_plt_imports.inc`, `r54p3_libcpp_exports.inc`, `r54p3_libcpp_lifted.o`.

`ddk_google_r54p3_compiler` depends on `r54p3_lift_cmpbe`, `mali_jit`, and (if
present) `r54p3_lift_libcpp`.

---

## 4. Quick reference — all runtime environment variables

| Variable | Binary(ies) | Purpose |
|----------|-------------|---------|
| `MALI_R55P0_SO` | pass_runner | Path to r55p0 driver `.so`. |
| `MALI_AOT_JOBS` | bionic2llvm | Default parallel jobs. |
| `MALI_AOT_CHUNK_MB` | bionic2llvm | Chunk size limit (MB). |
| `MALI_AOT_KEEP_LL` | bionic2llvm | Keep intermediate `.ll`. |
| `MALI_AOT_INSTRUMENT_CALLS` | bionic2llvm, libmali_jit | Toggle call instrumentation. |
| `HORIZON2LLVM_INSTRUMENT_CALLS` | bionic2llvm | Toggle call instrumentation. |
| `MALI_AOT_CLOSURE_MODE` | bionic2llvm | Closure mode override. |
| `MALI_AOT_FULL_CLOSURE` | bionic2llvm | Full closure toggle. |
| `MALI_AOT_CLOSURE_DEPTH` | bionic2llvm | Closure depth override. |
| `MALI_AOT_SEED_FILE` | bionic2llvm | Seed file override. |
| `MALI_AOT_SEED_DEPTH` | bionic2llvm | Extra seed depth. |
| `MALI_AOT_FULL_O2` | bionic2llvm, libmali_jit | Aggressive O2 codegen. |
| `MALI_AOT_JIT_O1` | bionic2llvm, libmali_jit | Force O1 in fast-JIT. |
| `MALI_AOT_JIT_NO_CACHE` | libmali_jit | Disable JIT `.so` cache. |
| `MALI_AOT_JIT_SPATIAL` | libmali_jit | Coalesce neighbor funcs. |
| `MALI_AOT_JIT_VERBOSE` | libmali_jit | Verbose JIT logging. |
| `MALI_AOT_JIT_KEEP_OBJ` | libmali_jit | Keep per-slice `.o`. |
| `MALI_AOT_JIT_LOG` | libmali_jit, oracle | JIT hit/batch logging. |
| `MALI_AOT_ICD_LOG` | oracle, libmali_jit | ICD/AOT logging. |
| `MALI_DDK_LIB` | oracle (also CMake) | Path to `libGLES_mali.so`. |
| `MALI_AOT_DRIVER_SO` | oracle | Alternate driver `.so`. |
| `MALI_AOT_LIBCPP_SO` | oracle (also CMake) | Path to `libc++_shared.so`. |
| `MALI0_EMU_BACKEND_LIB` | oracle | Custom Vulkan backend ICD. |
| `MALI_AOT_SKIP_INIT_ARRAY` | oracle | Skip DT_INIT_ARRAY. |
| `MALI_AOT_INIT_ARRAY_LIMIT` | oracle | Cap init-array entries. |
| `MALI_AOT_TRACE_INIT_ARRAY` | oracle | Trace init-array. |
| `MALI_AOT_DISABLE_JIT` | oracle | Disable fallback JIT. |
| `MALI_AOT_JIT_LIB` | oracle | Explicit `libmali_jit.so`. |
| `MALI_AOT_JIT_CACHE` | oracle | JIT cache dir. |
| `MALI_AOT_JIT_BATCH_MAX` | oracle | Max funcs per batch. |
| `MALI_AOT_JIT_SINGLE` | oracle | Force batch size 1. |
| `MALI_AOT_JIT_DEPTH` | oracle | JIT subgraph depth. |
| `MALI_AOT_JIT_PROFILE` | oracle | Profile output path. |
| `MALI_AOT_AUTO_UPDATE_SEEDS` | oracle | Toggle seed auto-merge. |
| `MALI_AOT_TRAP_UNHANDLED_PLT` | oracle | Abort on unhandled PLT. |
| `MALI_PLT_PROFILE` | oracle | Record PLT call counts. |
| `MALI_PROP_<NAME>` | oracle | Override guest system property. |
| `AOT_SO_DEBUG_FLAGS` / `MALI_SO_DEBUG_FLAGS` | oracle | Profiler bitmask. |
| `AOT_SO_STACK_TRACE` / `AOT_SO_RECORD_STACKFRAMES` / `MALI_SO_RECORD_STACKFRAMES` / `MALI_LIFTED_RECORD_STACKFRAMES` | oracle | Record stackframes. |
| `AOT_SO_TRACE_CALLS` / `MALI_SO_TRACE_CALLS` / `MALI_LIFTED_TRACE_CALLS` | oracle | Trace calls. |
| `AOT_SO_PROFILE_CALLS` / `MALI_SO_PROFILE_CALLS` / `MALI_LIFTED_PROFILE_CALLS` | oracle | Profile calls. |
| `AOT_SO_PROFILE_TOP_N` / `MALI_SO_PROFILE_TOP_N` | oracle | Profile top-N. |
| `MALI_SO_TRACE_STD` / `AOT_SO_TRACE_STD` | oracle | Don't suppress std frames. |
| `AOT_SO_RING` / `MALI_SO_RING` | oracle | Enable call ring. |
| `AOT_SO_NO_RING` / `MALI_SO_NO_RING` | oracle | Disable call ring. |
| `AOT_SO_TRACE_BB` / `MALI_SO_TRACE_BB` | oracle | Basic-block trace targets. |
| `AOT_SO_TRACE_BB_DUMP_EXIT` | oracle | Dump BB ring at exit. |

---

## 5. `diff_runner` — Single-Function Differential Runner

**Directory:** `diff_runner/`
**Purpose:** A standalone unit-function differential harness that compares
**`bionic2llvm` AOT/JIT execution on x86-64** against **reference AArch64
 execution under `qemu-aarch64-static`** for a single function inside an AArch64
shared library (e.g. `ddk/libGLES_mali.so`).

Both backends construct the identical guest address space:
- `libGLES_mali.so` mapped via `PT_LOAD` at `0x400000000` with identical
  `R_AARCH64_RELATIVE` relocations.
- Guest stack at `0x700000000` (8 MiB, default `sp = 0x7007f0000`).
- TLS at `0x701000000` (64 KiB, `tpidr_el0 = 0x701001000`).
- Pre-populated / watched regions (`--mem`, `--watch`) at identical guest addresses.

`aot_unit_runner` loads `libmali_jit.so` (`mali_jit_init_session` +
`mali_jit_compile_subgraph`) to lift and run the target RVA on x86-64.
`qemu_unit_harness` is a freestanding static AArch64 ELF (raw Linux syscalls, no
libc/sysroot) that runs the original AArch64 code via an inline-assembly
trampoline under `qemu-aarch64-static`. `diff_runner.py` compares AAPCS64 return
registers (`x0`, `x1`, `v0..v7`), callee-saved GPRs (`x19..x28`), `sp`, and all
watched memory regions, emitting JSON from each backend.

### 5.1 Targets / build rules (`diff_runner/CMakeLists.txt`)

| Target | Type | Produced artifact | Notes |
|--------|------|-------------------|-------|
| `aot_unit_runner` | executable | `aot_unit_runner` | Host x86-64 runner; links `dl`, `-Wl,--export-dynamic`. **Always built.** |
| `qemu_unit_harness_bin` | custom target (ALL) | `qemu_unit_harness` | Freestanding AArch64 harness. Built with `clang + ld.lld` if both found, else `aarch64-linux-gnu-gcc`, else skipped with a status message. |

`diff_runner` is a **separate CMake project** (`project(bionic2llvm_diff_runner
C CXX)`); it is not part of the top-level `oracles/CMakeLists.txt` build.

### 5.2 Building

```bash
# 1. Host aot_unit_runner (+ qemu_unit_harness if a cross toolchain is on PATH)
cmake -S diff_runner -B diff_runner/build
cmake --build diff_runner/build

# 2. If using the clang+lld bundled inside llvm-mingw (or any clang with ld.lld):
CLANG_AARCH64=/path/to/llvm-mingw/bin/clang \
  bash diff_runner/build_qemu_harness.sh diff_runner/build/qemu_unit_harness
```

`build_qemu_harness.sh` tries, in order: `$CLANG_AARCH64` (must be executable),
then `clang` + `ld.lld` on `PATH`, then `aarch64-linux-gnu-gcc`. Output path is
`$1` or `build/qemu_unit_harness`.

### 5.3 `diff_runner.py` — the orchestrator (all flags)

| Flag | Argument | Default | Description |
|------|----------|---------|-------------|
| `--so` | `<path>` | *(required)* | AArch64 shared library (e.g. `ddk/libGLES_mali.so`). |
| `--rva` | `<hex>` | *(required)* | Hex RVA of the target function. |
| `--aot-runner` | `<path>` | `./build/aot_unit_runner` | Path to the host `aot_unit_runner`. |
| `--jit-lib` | `<path>` | *(required)* | Path to `libmali_jit.so`. |
| `--cache-dir` | `<dir>` | `.diff_jit_cache` | JIT cache dir (must be on an executable filesystem). |
| `--max-funcs` | `<int>` | `16` | Max functions in the JIT subgraph. |
| `--max-depth` | `<int>` | `2` | Max call depth in the JIT subgraph. |
| `--qemu` | `<path>` | `qemu-aarch64-static` | Path to the qemu-aarch64 binary. |
| `--qemu-sysroot` | `<dir>` | `""` | Optional `-L` sysroot for a dynamically linked harness. |
| `--qemu-harness` | `<path>` | `./build/qemu_unit_harness` | Path to the AArch64 harness. |
| `--sp` | `<hex>` | `""` | Initial guest SP (backend default `0x7007f0000`). |
| `--reg` | `name=value` | `[]` (repeatable) | Register init, e.g. `x0=0x1234` or `v0=001122...`. |
| `--mem` | `<hex_addr>:<hex_bytes>` | `[]` (repeatable) | Pre-populated memory region. |
| `--watch` | `<hex_addr>:<dec_len>` | `[]` (repeatable) | Watch-only memory region. |
| `--check-gprs` | `<csv>` | `0,1,19,20,21,22,23,24,25,26,27,28` | GPR indices to compare (AAPCS64 return + callee-saved). |
| `--check-vecs` | `<csv>` | `0,1,2,3,4,5,6,7` | SIMD vector indices to compare (`v0..v7`). |
| `--strict-scratch` | — | off | Also compare caller-saved scratch GPRs `x0..x28` and `v0..v31`. |
| `--fuzz` | `<int>` | `0` | Run N randomized input trials on `--fuzz-regs`. |
| `--fuzz-regs` | `<csv>` | `x0,x1` | GPRs to randomize in `--fuzz` mode. |
| `--seed` | `<int>` | `42` | PRNG seed for `--fuzz` mode. |
| `--timeout` | `<int>` | `30` | Per-run timeout in seconds. |

`--fuzz` uses edge values `[0, 1, 2, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
0xFFFFFFFFFFFFFFFF]` for the first trials, then random 64-bit values. Each trial
runs both backends and diffs the selected registers/memory; exit is non-zero if
any trial fails or diverges.

### 5.4 `aot_unit_runner` / `qemu_unit_harness` flags (shared `diff_case.h` parser)

Both binaries accept the same core arguments (the harness additionally tolerates
and ignores `--jit-lib` / `--cache-dir` / `--max-funcs` / `--max-depth`, which are
AOT-only):

| Flag | Argument | Description |
|------|----------|-------------|
| `--so` | `<path>` | AArch64 shared library (required). |
| `--rva` | `<hex>` | Target function RVA (required, non-zero). |
| `--jit-lib` | `<path>` | `libmali_jit.so` (required by `aot_unit_runner`). |
| `--cache-dir` | `<dir>` | JIT cache dir. |
| `--max-funcs` | `<int>` | Max JIT subgraph functions (default `16`). |
| `--max-depth` | `<int>` | Max JIT call depth (default `2`). |
| `--sp` | `<hex>` | Initial guest SP. |
| `--x<N>` | `<hex>` | Set GPR `x<N>` (`N` in `0..30`). |
| `--v<N>` | `<hex bytes>` | Set SIMD register `v<N>` (`N` in `0..31`, up to 16 bytes). |
| `--mem` | `<hex_addr>:<hex_bytes>` | Pre-populated memory (max 32 regions). |
| `--watch` | `<hex_addr>:<dec_len>` | Watch-only memory. |

There are **no environment variables** read by `diff_runner` itself; the JIT
cache and `libmali_jit.so` it loads honor the `MALI_AOT_*` variables documented
in §2.2/§2.4 (e.g. `MALI_AOT_JIT_NO_CACHE`, `MALI_AOT_JIT_VERBOSE`).

### 5.5 Worked examples

```bash
# Single test case with explicit registers and memory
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

# Differential fuzzing: 20 randomized + edge-case inputs on x0, x1
python3 diff_runner/diff_runner.py \
  --so ddk/libGLES_mali.so \
  --rva 0x2daec00 \
  --aot-runner diff_runner/build/aot_unit_runner \
  --jit-lib build/libmali_jit.so \
  --qemu /path/to/qemu-aarch64-static \
  --qemu-harness diff_runner/build/qemu_unit_harness \
  --fuzz 20 --fuzz-regs x0,x1 --seed 7

# Strict mode: compare all GPRs and vectors, longer timeout
python3 diff_runner/diff_runner.py --so ddk/libGLES_mali.so --rva 0x2e99cd0 \
  --jit-lib build/libmali_jit.so --strict-scratch --timeout 120
```

---

## 6. CI build reference

`.github/workflows/ddk-google-r54p3-compiler-{bookworm,trixie}.yml` build the
`ddk_google_r54p3_compiler` target inside Debian containers with LLVM 21 from
`apt.llvm.org`:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DLLVM21_CONFIG=/usr/bin/llvm-config-21 \
      -DMALI_AOT_LIFT_JOBS=16 -DMALI_AOT_COMPILE_JOBS=16
cmake --build build --target ddk_google_r54p3_compiler -j "$(nproc)"
```

`MALI_AOT_LIFT_JOBS` (default `4`) and `MALI_AOT_COMPILE_JOBS` (default `8`)
set the parallelism of the bionic2llvm "Lifting r54p3 cmpbe closure" step — the
former for the RAM-heavy lift (`MALI_AOT_JOBS` env), the latter for the
`--compile-ll-dir` `-j` flag. CI overrides both with `16` to oversubscribe the
4-vCPU runner; local builds keep the conservative defaults.

They then stage two bundles (`jit` = with `libmali_jit.so` + `libLLVM-21.so.1`,
`nojit` = AOT only), each with a `run.sh` launcher that pins `LD_LIBRARY_PATH`
to the bundle directory, plus a relinked static library
`libddk_google_r54p3_compiler-bookworm.a`.