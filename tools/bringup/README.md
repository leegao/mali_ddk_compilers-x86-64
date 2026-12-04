# `tools/bringup/` — Mali DDK Bringup Automation Toolkit

Pure-Python (zero external dependencies) CLI tools for onboarding AArch64 `libGLES_mali*.so` DDKs across all three Mali families (Valhall CSF, Valhall JM, and Bifrost JM) into `src/ddk_compiler/` and `bifrost_oracle_runtime/`.

## Tools

- **`elf_aarch64.py`**: Lightweight ELF64 + AArch64 instruction decoder (`ADRP`, `ADD`, `BL`, `B`, `LDP`, `LDR`, `LDRB`, `STR`, `CBZ`/`CBNZ`, `TBNZ`, plus `RELR`/`APS2` parsers) with upfront section-header integrity verification (`e_shoff + e_shnum*e_shentsize <= file_size`).
- **`ddk_probe.py`**: Inspects an AArch64 `libGLES_mali*.so` and automatically recovers:
  - ELF build-id, vendor, DDK version string, `.text`/`.bss` bounds, PLT count, and supported GPU list.
  - `cmpbe` context offsets (`ctx_malloc_offset`, `ctx_free_offset`, `ctx_gpu_id_offset`, `ctx_spirv_flag_offset` including 1-instruction stack-spill reloads, and `compile_out_results_stack_offset` via `[sp]` or frame-pointer `LDP [x29]`).
  - Default GPU ID for legacy JM drivers via both 4-byte `B` tail-calls and 20-byte `BL` wrappers (`0x110001` Mali-G77 on `r32p1-jm`, `0x120100` on `r32p1-bifrost`, `0x0e0001` Mali-G72 on `exynos9810-r38p1-bifrost`) and inferred `cmpbe_chunks` ABI version (`32`, `38`, `44`, `49`, `54`, `55`).
  - Internal mempool/MBS2 RVAs (`_essl_mempool_tracker_init`, `_essl_mempool_init`, `_essl_mempool_alloc` via direct `BL` or GOT `ADRP+LDR`, `cmpbe_chunk_stream_init_for_read`, `cmpbe_chunk_read_MBS2`) and `_essl_mempool_init` return convention (`0` vs `1`).
- **`pass_recover.py`**: Recovers hookable pass names and `.data.rel.ro` patch RVAs across LLVM 9/11 LegacyPM and LLVM 14/15+ NewPM:
  - CMPBE LIR 32-byte pass descriptors (`kind=0`).
  - LLVM NewPM `PassModel` vtables (`kind=2` module, `kind=3` function).
  - Valhall & Bifrost `MachineFunctionPass` vtables (`kind=4`, auto-detecting LLVM 9/11 `+0x80` vs LLVM 14+ `+0x88` slot layout).
  - LLVM 9/11 LegacyPM `FunctionPass` / `ModulePass` vtables (`kind=5`, slot `+0x78`).
- **`gen_ddk_artifacts.py`**: Single-command generator (`--runtime valhall|bifrost`, optional `--out-dir`) that writes `pass_hooks_<tag>.inc`, `bootstrap_seeds_<tag>.txt`, and `ddk_profile_<tag>.cpp`.
- **`ddk_audit.py`**: Pre-flight compatibility auditor across one or more `libGLES_mali*.so` binaries (`--json`, `--allow-elf32`); verifies ELF64 integrity, relocations, all 11 ABI fields, pass hooks, and `cmpbe_chunks` version, and gracefully inspects ELF32 ARMv7/Thumb-2 binaries without crashing.
- **`ddk_diff.py`**: Compares 2+ Mali DDK binaries side-by-side and flags ABI shifts (`[DIFF]`).

## Example Workflow for a New DDK

```bash
# 1. Preflight audit across all DDKs
python3 tools/bringup/ddk_audit.py ddk/libGLES_mali*.so

# 2. Generate artifacts (use --runtime bifrost for Bifrost JM drivers)
python3 tools/bringup/gen_ddk_artifacts.py --runtime bifrost \
    ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so exynos_r38p1_bifrost-starlte

# 3. Emit 9,500 pruned RCC AOT seeds
python3 tools/seeds/cli.py emit-seeds \
    --so ddk/libGLES_mali-exynos9810-exynose-r38p1-bifrost.so \
    --max-funcs 9500 --prune-debug \
    --bootstrap-seeds bifrost_oracle_runtime/profiles/bootstrap_seeds_exynos_r38p1_bifrost-starlte.txt \
    --out bifrost_oracle_runtime/profiles/aot_seeds_exynos_r38p1_bifrost-starlte.txt \
    --tag exynos_r38p1_bifrost-starlte
```
