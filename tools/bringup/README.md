# `tools/bringup/` — Mali DDK Bringup Automation Toolkit

Pure-Python (zero external dependencies) CLI tools for onboarding new stripped or symbolicated AArch64 `libGLES_mali*.so` DDKs (both CSF and Job Manager Valhall generations) into the multi-DDK oracle runtime.

## Tools

- **`elf_aarch64.py`**: Lightweight ELF64 + AArch64 instruction decoder (`ADRP`, `ADD`, `BL`, `B`, `LDP`, `LDR`, `LDRB`, `STR`, `CBZ`/`CBNZ`, `TBNZ`, plus `RELR` and `APS2` relocation parsers).
- **`ddk_probe.py`**: Inspects an AArch64 `libGLES_mali*.so` and automatically recovers:
  - ELF build-id, vendor, DDK version string, `.text`/`.bss` bounds, PLT count, and supported GPU list.
  - `cmpbe` context offsets (`ctx_malloc_offset`, `ctx_free_offset`, `ctx_gpu_id_offset`, `ctx_spirv_flag_offset`, `out_results_stack_off`).
  - Default GPU ID for legacy JM drivers (e.g. `0x110001` for Mali-G77 on `r32p1-jm`) and inferred `cmpbe_chunks` ABI version (`32`, `38`, `44`, `49`, `54`, `55`).
  - Internal mempool/MBS2 RVAs (`_essl_mempool_tracker_init`, `_essl_mempool_init`, `_essl_mempool_alloc` via direct `BL` or GOT `ADRP+LDR`, `cmpbe_chunk_stream_init_for_read`, `cmpbe_chunk_read_MBS2`) and `_essl_mempool_init` return convention (`0` vs `1`).
  - Emits a ready-to-compile C++ profile via `--emit-profile <ddk_tag>`.
- **`pass_recover.py`**: Recovers hookable pass names and `.data.rel.ro` patch RVAs from stripped binaries across both LLVM 9 LegacyPM and LLVM 14/15+ NewPM:
  - CMPBE LIR 32-byte pass descriptors (`kind=0`).
  - LLVM NewPM `PassModel` vtables (`kind=2` module, `kind=3` function).
  - Valhall `MachineFunctionPass` vtables (`kind=4`, auto-detecting LLVM 9 `+0x80` vs LLVM 14+ `+0x88` slot layout).
  - LLVM 9 LegacyPM `FunctionPass` / `ModulePass` vtables (`kind=5`, slot `+0x78`).
  - Emits `oracle_runtime/profiles/pass_hooks_<ddk_tag>.inc` via `--emit-cpp <ddk_tag>`.
- **`gen_ddk_artifacts.py`**: Single-command generator that runs `ddk_probe.py` and `pass_recover.py` and writes `pass_hooks_<tag>.inc`, `bootstrap_seeds_<tag>.txt`, and `ddk_profile_<tag>.cpp` into `oracle_runtime/profiles/`.
- **`ddk_audit.py`**: Pre-flight compatibility auditor across one or more `libGLES_mali*.so` binaries; verifies relocations, context offsets, mempool/MBS2 RVAs, pass hooks, and `cmpbe_chunks` version in one summary table.
- **`ddk_diff.py`**: Compares 2+ Mali DDK binaries side-by-side and flags ABI shifts (`[DIFF]`).

## Example Workflow for a New DDK

```bash
python3 tools/bringup/ddk_audit.py ddk/libGLES_mali-ares-mtk-r32p1-jm.so
python3 tools/bringup/gen_ddk_artifacts.py ddk/libGLES_mali-ares-mtk-r32p1-jm.so mtk_r32p1_jm
python3 tools/seeds/cli.py emit-seeds \
    --so ddk/libGLES_mali-ares-mtk-r32p1-jm.so \
    --max-funcs 9500 --prune-debug \
    --bootstrap-seeds oracle_runtime/profiles/bootstrap_seeds_mtk_r32p1_jm.txt \
    --out oracle_runtime/profiles/aot_seeds_mtk_r32p1_jm.txt \
    --tag mtk_r32p1_jm
```
