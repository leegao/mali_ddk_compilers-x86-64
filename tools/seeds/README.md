# `tools/seeds` — Out-of-Loop AOT Closure Bootstrapping (RCC)

Standalone subproject for computing minimal-miss AOT function closures for lifted Mali Valhall shader compilers (`ddk_<vendor>_<ver>_compiler`), usable both during initial DDK bringup and out-of-loop for iterative seed refinement.

## How It Works

1. **Stage 1 (`elf_reloc.py`, `rcc_closure.py`)**: Extracts `cmpbe_v2_*` exports + optional recovered pass RVAs (`bootstrap_seeds_<tag>.txt`) and constructs a subsystem stop-list (`vk*`, `gl*`, `egl*`, `cl*`, `gralloc*`).
2. **Stage 2 (`vtable_finder.py`)**: Decodes `.relr.dyn` (`SHT_RELR` / `SHT_ANDROID_RELR`) and `.rela.dyn` to recover Itanium C++ ABI vtables (`V_all`) and static function-pointer dispatch arrays (`T_fnptr`) in `.data.rel.ro` / `.data` **without RTTI or `.symtab`**.
3. **Stage 3 (`rcc_closure.py`)**: Runs a monotone worklist fixpoint (Reachable-Class Closure) scanning AArch64 `BL`/`B` direct edges and `ADRP+ADD`/`ADR` address materializations to expand instantiated C++ vtables, function-pointer tables, and inline callbacks.
4. **Stage 4 (`cli.py harvest-jit`)**: Harvests `jit_rva_*.so` misses from `MALI_AOT_JIT_CACHE` and merges their transitive RCC closure into a version-controlled seed file.

## Usage

```bash
# Analyze vtable & RCC closure stats on any stripped or symbolicated DDK .so
python3 tools/seeds/cli.py analyze \
  --so ddk/libGLES_mali-X6871-mtk-r54p1.so \
  --bootstrap-seeds src/ddk_compiler/profiles/bootstrap_seeds_mtk-r54p1-X6871.txt

# Evaluate recall & contamination against empirical ground truth
python3 tools/seeds/cli.py eval \
  --so ddk/libGLES_mali.so \
  --bootstrap-seeds src/ddk_compiler/profiles/bootstrap_seeds_google_r54p3.txt \
  --ground-truth aot_seeds.txt

# Emit a standalone seed file for bionic2llvm --seed-file / --bootstrap-seeds
python3 tools/seeds/cli.py emit-seeds \
  --so ddk/libGLES_mali-X6871-mtk-r54p1.so \
  --bootstrap-seeds src/ddk_compiler/profiles/bootstrap_seeds_mtk-r54p1-X6871.txt \
  --tag mtk-r54p1-X6871 \
  --out /tmp/rcc_seeds_mtk-r54p1-X6871.txt

# Harvest runtime JIT misses out-of-loop and merge their RCC closure
python3 tools/seeds/cli.py harvest-jit \
  --so ddk/libGLES_mali-X6871-mtk-r54p1.so \
  --base-seeds src/ddk_compiler/profiles/bootstrap_seeds_mtk-r54p1-X6871.txt \
  --jit-cache-dir /path/to/jit_cache/mtk-r54p1-X6871_e211b92d \
  --tag mtk-r54p1-X6871 \
  --out /tmp/merged_seeds_mtk-r54p1-X6871.txt
```
