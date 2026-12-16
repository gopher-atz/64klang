# Changes to upstream files

The port builds upstream's engine sources (`64klang3/src/core`) as they are, plus the files in `wasm/`. Five lines of
upstream code are changed, each marked `k64wasm patch`. Base: upstream `29ef1a3` (2026-07-20).

## `64klang3/src/core/platform.h` (1 line)

`k64_cpuid` takes the no-op branch on WebAssembly as it does on ARM:

```c
#if defined(K64_USE_NEON) || defined(__wasm__) // k64wasm patch: no cpuid
```

The x86 `cpuid` inline assembly does not compile for wasm32.

## `64klang3/src/core/SynthNode.cpp` (4 lines: SAMPLER and WTFOSC)

The null-table guards that upstream compiles only for the VST are also compiled off Windows:

```c
#if defined(COMPILE_VSTI) || !defined(_WIN32) // k64wasm patch
```

Off Windows the GSM sample tables and GM.DLS are stubbed (no ACM, no `gm.dls`), so their table pointers stay null. The
VST guards against that; the player build did not, and dereferenced the null pointer: a segfault in a native macOS
player build (Linux not tried), garbage in wasm. With the guard those nodes are silent, as in the macOS/Linux VST. On Windows nothing
changes. This also fixes upstream's native macOS player build for songs with Sampler or GM.DLS nodes.

## Not patched

- `_64klang_Render` / `_64klang_Tick` set MXCSR (round-toward-zero, flush-to-zero). WebAssembly has no rounding modes, so
  `wasm/src/k64w.cpp` has its own render loop (the same loop, split into chunks) and the rounding difference is handled in
  `wasm/include/immintrin.h` (see README, "Accuracy").
- The SSE intrinsics: `wasm/include/immintrin.h` and `smmintrin.h` are found before any system header (`-nostdinc++`,
  `-ffreestanding`), so the engine's `#include <immintrin.h>` gets the SIMD128 mapping without a source change.
