# `tools/bringup/` — Mali DDK Bringup Automation Toolkit

Pure-Python (zero external dependencies) CLI tools for onboarding new stripped or symbolicated AArch64 `libGLES_mali*.so` DDKs into the multi-DDK oracle runtime.

## Tools

- **`elf_aarch64.py`**: Lightweight ELF64 + AArch64 instruction decoder (`ADRP`, `ADD`, `BL`, `B`, `LDP`, `LDR`, `LDRB`, `STR`, `CBZ`/`CBNZ`, `TBNZ`).
- **`ddk_probe.py`**: Inspects an AArch64 `libGLES_mali*.so` and automatically recovers:
  - ELF build-id, vendor, DDK version string, `.text`/`.bss` bounds, PLT count, and supported GPU list.
  - `cmpbe` context offsets (`ctx_malloc_offset`, `ctx_free_offset`, `ctx_gpu_id_offset`, `ctx_spirv_flag_offset`).
  - Internal mempool/MBS2 RVAs (`_essl_mempool_tracker_init`, `_essl_mempool_init`, `_essl_mempool_alloc`, `cmpbe_chunk_stream_init_for_read`, `cmpbe_chunk_read_MBS2`) and `_essl_mempool_init` return convention (`0` vs `1`).
  - Emits a ready-to-compile C++ profile via `--emit-profile <ddk_tag>`.
- **`pass_recover.py`**: Recovers hookable pass names and `.data.rel.ro` patch RVAs from stripped binaries:
  - CMPBE LIR 32-byte pass descriptors (`+0x00` `.rodata` name ptr, `+0x10` fn ptr).
  - LLVM NewPM `PassModel` vtables (`slot + 0x10` = `name()` returning `StringRef`).
  - Valhall `MachineFunctionPass` vtables (`getPassName()` slot + `0x88` = `runOnMachineFunction`).
  - Emits `oracle_runtime/profiles/pass_hooks_<ddk_tag>.inc` via `--emit-cpp <ddk_tag>`.
- **`ddk_diff.py`**: Compares 2+ Mali DDK binaries side-by-side and flags ABI shifts (`[DIFF]`).

## Example Workflow for a New DDK

```bash
python3 tools/bringup/ddk_diff.py ddk/libGLES_mali.so ddk/libGLES_mali.r44p1.so ddk/libGLES_mali-corat-mtk-r38p1.so
python3 tools/bringup/pass_recover.py ddk/libGLES_mali-corat-mtk-r38p1.so --emit-cpp mtk_r38p1 \
    > oracle_runtime/profiles/pass_hooks_mtk_r38p1.inc
python3 tools/bringup/ddk_probe.py ddk/libGLES_mali-corat-mtk-r38p1.so --emit-profile mtk_r38p1 \
    > oracle_runtime/profiles/ddk_profile_mtk_r38p1.cpp
```
