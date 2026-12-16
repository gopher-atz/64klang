# 64klang in WebAssembly

The 64klang3 player engine compiled to WebAssembly, for 64k-style productions in the browser: the song renders in a
worker, sample for sample like the SSE engine, and plays while it renders. Built with plain clang and LLD, no
emscripten, no libc: the module imports only `Math.sin` and `Math.cos`.

- **Same sound as the x86 engine.** A build with `NEAREST=1` is bit-identical to the engine compiled natively for x86_64
  SSE4.1 (checked by `test/test.sh`, see [Accuracy](#accuracy)).
- **Cut to the song.** As with upstream's player, the engine is compiled with the `*_SKIP` defines of the song's
  `64k2Patch.h`, so only the nodes the song uses end up in the wasm: 17 KB for the demo song here, 50 KB for upstream's
  example song.
- **Streaming playback.** `js/player.mjs` renders in a worker and plays through an AudioWorklet; playback starts as soon
  as the renderer will stay ahead of it.
- **Script authoring.** `tools/k64gen.py` writes `64k2Patch.h` + `64k2Song.h` from Python, in the format the plugin's
  Export Patch / Export Song writes, so songs can be made without the plugin's GUI.

The upstream engine sources are built unchanged except for five lines (see [PATCHES.md](PATCHES.md)).

## Quick start

```sh
wasm/build.sh wasm/example/demo wasm/build/demo        # -> k64.wasm, song.k64, song.k64c
node wasm/js/render.mjs wasm/build/demo/k64.wasm wasm/build/demo/song.k64c demo.wav
python3 -m http.server -d wasm 8642                    # then open http://localhost:8642/example/
```

Your own song: export patch and song from the 64klang3 plugin (Export Patch, Export Song: `64k2Patch.h` + `64k2Song.h`),
put both headers in a directory and run `wasm/build.sh <that-dir> <out-dir>`. Upstream's example song:
`wasm/build.sh 64klang3/player wasm/build/upstream`, then `example/index.html?song=upstream`.

## Toolchain

| Tool | What for | Tested with |
|---|---|---|
| clang++ with the `wasm32` target | the engine | Homebrew LLVM clang 23 (Apple's clang has no wasm32 target) |
| an LLD for wasm: `wasm-ld`, or `rust-lld -flavor wasm` | linking | rustup's `rust-lld` (LLD 23) |
| a host C++ compiler | `tools/pack.cpp` (turns the headers into a song pack) | Apple clang 21 |
| python3 + node | `tools/compact.py` (compact pack, checked through node), tests | python 3.15, node 24 |

`build.sh` finds them itself (Homebrew LLVM, then PATH; `wasm-ld`, then rustup's `rust-lld`); override with `CLANG=`,
`WASM_LD=`, `HOSTCXX=`. Options: `OPT=-Os` (12-15 % smaller, about 10-15 % slower, same samples), `NEAREST=1` (see
Accuracy), `BLOBS=1` (the full-feature `USE_BLOBS` engine for the plugin's `.blob` exports; it builds, 57.7 KB, but has
not been run: no `.blob` test data).

Compiler flags: `--target=wasm32 -O3 -msimd128 -mbulk-memory -mnontrapping-fptoint -ffreestanding -nostdlib -nostdinc++
-fno-exceptions -fno-rtti`. Needs WebAssembly SIMD128, bulk memory and non-trapping float-to-int; tested in Chrome 159
and node 24.

## How it works

- `include/immintrin.h` maps the 45 SSE2/SSE4.1 intrinsics the engine uses onto `wasm_simd128.h` (f64x2 / i64x2), keeping
  x86 semantics where the obvious wasm op differs: `minpd`/`maxpd` operand order on NaN (via `pmin`/`pmax`), `blendv` on
  the sign bit, `mul_epi32` on lanes 0 and 2, `andnot`'s operand order, `cvtpd_epi32` rounding.
- `src/runtime.cpp`: `memcpy`/`memset`/`memmove` (bulk memory) and a size-class `malloc`/`free` over `memory.grow`.
- `src/k64w.cpp`: the exports. `k64w_alloc(bytes)`, `k64w_init(patch, const1, const2, maxOffset, song)` (returns the song
  length in samples), `k64w_render(dst, frames)` (renders up to `frames` event frames as interleaved stereo float32 into
  `dst`, returns the samples written, 0 at the end), `k64w_frame_size()`, `k64w_position()`, `k64w_heap_bytes()`. The
  render loop is upstream's `_64klang_Render`, split into chunks.
- Song packs: `song.k64` = `"K64S"`, five u32 (mono constant offset, stereo constant offset, max offset, patch bytes, song
  bytes), the patch WORDs, the song bytes as the engine reads them. `song.k64c` = the same with the event times as varint
  row deltas on the coarsest musical grid that fits (`tools/compact.py`; `expandK64` in `js/k64.mjs` restores the
  `K64S` bytes exactly, and the build checks that round trip). The demo's song (every event on a 32nd): 1,437 -> 825
  bytes; a song recorded live with events off any grid gains less (upstream example: 21,907 -> 14,160 bytes).

## Using it from JavaScript

Offline (node, a worker, or a page):

```js
import { loadK64, renderSong } from './js/k64.mjs';
const k = await loadK64(await (await fetch('k64.wasm')).arrayBuffer());
const { left, right, length } = renderSong(k, await (await fetch('song.k64c')).arrayBuffer(), (p) => console.log(p));
```

Streaming (browser):

```js
import { createK64Player } from './js/player.mjs';
const player = await createK64Player({ wasm: 'k64.wasm', pack: 'song.k64c' });
await player.ready;                       // rendered far enough ahead
button.onclick = () => player.play();     // AudioContext.resume() needs a user gesture
```

`player.ready` resolves once the whole song is rendered, or once at least a second is rendered and the rest is predicted
(at the speed so far) to finish within 85 % of the song's length (`margin`). The default AudioContext runs at 44100 Hz,
the engine's rate; pass `context` with another rate and the worklet resamples linearly. The player exposes
`currentTime`, `duration`, `rendered`, `speed`, `done`, `underruns`, `pause()`, `onprogress`, `onended`, `onerror`.
`js/k64-worker.mjs` must be served next to `player.mjs` (it is a module worker).

## Authoring by script

`tools/k64gen.py` writes player-mode headers: nodes by name with their inputs (other nodes, mono or stereo constants),
voice graphs per channel, channel roots, a master chain, and a song of notes and CCs. Parameter mappings taken from
`SynthNode.cpp` turn seconds, Hz, dB and semitones into node inputs (`t_adsr`, `f_map`, `q_map`, `db_in`, `hz`,
`semis`, `lfo_hz`), and the `*_SKIP` defines are derived from the nodes and modes used. `example/make-demo.py` is a
short, commented example (kick, hat, clap, bass, pad, reverb; 105 nodes):

```sh
python3 wasm/example/make-demo.py            # rewrites wasm/example/demo/64k2Patch.h + 64k2Song.h
```

Differences from the plugin's export: float constants keep their low byte (the plugin zeroes it for compression);
`REVERB` is never skipped (in player mode `VOICEMANAGER`'s init is `REVERB_init`, so a `REVERB_SKIP` build does not
link); ADSR is always built without trigger/gate inputs. Node types without a k64gen entry (samplers, formula, etc.)
need one in `REFS`/`MODED` first.

## Accuracy

Upstream's player renders with MXCSR set to round-toward-zero plus flush-to-zero/denormals-are-zero. WebAssembly
arithmetic is always round-to-nearest without flushing, so a bit-exact match with the Windows player is not possible.
What is exact:

- **`NEAREST=1` build == x86_64 SSE4.1 at round-to-nearest.** `cvtpd_epi32` rounds to nearest, as x86 does with MXCSR at
  its default. `test/test.sh` compiles the engine natively for x86_64 with `-msse4.1` (`test/native-ref.cpp`, the same
  render loop, MXCSR untouched; on Apple Silicon it runs under Rosetta 2) and compares SHA-256 of the float output: equal
  for the demo (19.4 s) and the first 60 s of upstream's example song. Control: the shipped build gives a different hash
  on the upstream song, so the comparison does tell the rounding modes apart. A break-it (swapping `andnot`'s operands in
  the shim) fails both comparisons.
- **The shipped build** truncates in `cvtpd_epi32`, as the player's round-toward-zero and upstream's NEON path do. The
  rest of the arithmetic still rounds to nearest, so it differs from the Windows player in the last bits from the first
  sample (about 1e-12). On upstream's example song the render stays within 1e-6 of the Windows-path render for 14.9 s;
  after that a feedback node amplifies the difference and the waveforms drift apart (max 1.22, mean 0.051 over the whole
  song), with loudness per 5 s window within 1 dB almost everywhere and 3.2 dB at worst. For scale: upstream's own arm64
  NEON build differs from the x86 player by as much per sample (mean 0.050) and is much further off in loudness (silent
  where the intro plays, 10 dB quiet at 120-135 s).
- `Math.sin`/`Math.cos` are used once per FFT; JS engines may differ in their last bit, so hashes are pinned for V8
  (node, Chrome).

## Numbers

Measured on an Apple M5 Max; render speeds vary up to 2x with machine load.

| Song | Engine wasm (-O3) | Song pack | Render speed |
|---|---|---|---|
| demo here (5 channels, 105 nodes, 19.4 s) | 17.1 KB, 6.1 KB gzip (-Os 14.6 / 5.5) | 2.5 KB, 1.8 KB compact | 17-26x realtime (node); 32-35x in Chrome's worker |
| upstream example (16 channels, 278.5 s) | 50.2 KB, 16.8 KB gzip (-Os 44.0 / 15.1) | 37.9 KB, 30.2 KB compact | 1.6-2.2x realtime for the whole song (node, Chrome's worker); 4.4-5.0x for the first 60 s |
| a 234 s industrial soundtrack (462 nodes, 27 node types, k64gen) | 21.0 KB; 5.0 KB through the demo's packer (-Os 18.3 KB) | 16.2 KB compact | 5.0x realtime idle; 5.5x in Chrome's worker |
| full-feature `USE_BLOBS` engine | 57.7 KB, 18.5 KB gzip | | not run |

For comparison, upstream's example song natively on the same Mac: arm64 NEON 1.3-1.5x realtime, x86_64 SSE4.1 under
Rosetta 1.3x. Memory: 5 MB for the demo, 383 MB for upstream's example song (its reverbs and delay lines; the size-class
allocator rounds every block up to a power of two).

## Limits

- **Windows-only nodes are silent**, as in upstream's macOS/Linux builds: Sampler (GSM 6.10 via Windows ACM), GM.DLS
  Sampler (reads `gm.dls`) and SAPI speech. Upstream's example song uses 23 Sampler, 19 GM.DLS and 2 SAPI nodes, so in
  this port it plays without its sampled drums, GM instruments and speech; the synthesised parts play (its first 20 s are
  almost silent).
- **Heavy songs may not render in realtime on slow machines.** Upstream's example song renders at 1.6x realtime here;
  on a machine three times slower it would not keep up, and `player.ready` would wait (up to most of the song's length)
  before playback can start. Light songs stream within a second. Rendering everything before the demo starts is the
  safe option for heavy songs: `renderSong`, or wait for `player.done`.
- 44100 Hz only, as the engine.
- The plugin's `.blob` path (`BLOBS=1`) builds but is untested.

## Tests

```sh
wasm/test/test.sh                     # builds, x86 equivalence (needs x86_64 or Rosetta 2), reference hashes, smoke
node wasm/test/browser-check.mjs demo # optional: headless Chrome, streams the demo to the end (needs puppeteer-core)
```

`test.sh` checks: the committed demo headers are what `make-demo.py` generates; the compact pack renders the same samples
as the engine's pack; `NEAREST=1` wasm == native x86_64 SSE4.1 (demo, and the first 60 s of upstream's example song) with
the control above; SHA-256 of four renders against `test/reference.json` (`UPDATE=1` rewrites it; the hashes pin V8's
`Math.sin`/`cos`); no NaN/Inf; the demo's length and level. `browser-check.mjs` plays the demo through `player.mjs` in
headless Chrome (pass a rate, e.g. `demo 48000`, for the resampling path) and fails on any underrun.
On this Mac it streams
the demo (ready after 0.45 s) and upstream's 278.5 s example song (ready after 1.1 s, rendering at 2.2x) to the end
with 0 underruns.

## Files

| Path | |
|---|---|
| `build.sh` | builds `k64.wasm` + song packs for a song directory |
| `include/` | freestanding headers: the SSE -> SIMD128 shim, `cmath`/`cstring`/... stubs |
| `src/runtime.cpp`, `src/k64w.cpp`, `src/imports.txt` | memory functions + allocator, the exports, the allowed imports |
| `tools/pack.cpp`, `tools/compact.py` | headers -> `song.k64`; `song.k64` -> `song.k64c` |
| `tools/k64gen.py` | script authoring |
| `js/k64.mjs`, `js/player.mjs`, `js/k64-worker.mjs`, `js/render.mjs` | loader + offline render, streaming player, its worker, node CLI |
| `example/` | `make-demo.py`, the generated `demo/` headers, `index.html` (streaming player page) |
| `test/` | `test.sh`, `native-ref.cpp`, `reference.json`, `browser-check.mjs` |

## Credits and licence

64klang is by **Dominik Ries (gopher / Alcatraz)**, MIT licence (see [../LICENSE](../LICENSE)); upstream:
https://github.com/gopher-atz/64klang. The WebAssembly port in this directory is released under the same MIT licence:
WebAssembly port © 2026 Reza Esmaili, MIT.
