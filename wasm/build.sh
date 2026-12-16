#!/usr/bin/env bash
# wasm/build.sh <song-dir> <out-dir>
#
# Builds the 64klang3 player engine for WebAssembly, cut to one song, and the song pack the wasm loads at runtime.
#   <song-dir>  holds 64k2Patch.h + 64k2Song.h (the plugin's "Export Patch" / "Export Song", or wasm/tools/k64gen.py)
#   <out-dir>   gets k64.wasm (the engine with the song's *_SKIP defines), song.k64 (patch + song) and song.k64c (the same,
#               event times compacted; js/k64.mjs expands it)
#
# Toolchain (no emscripten): a clang with the wasm32 target and an LLD for wasm (wasm-ld, or rust-lld -flavor wasm),
# a host C++ compiler for the packer, python3 + node for the compact pack.
# Environment:
#   CLANG=...       clang++ with wasm32 (default: Homebrew LLVM, then clang++ on PATH)
#   WASM_LD=...     wasm-ld (default: wasm-ld on PATH, else rustup's rust-lld)
#   HOSTCXX=...     host compiler for tools/pack.cpp (default: c++)
#   OPT=-Os         optimisation (default -O3; -Os is ~13 % smaller, ~10-15 % slower, same output)
#   NEAREST=1       cvtpd_epi32 rounds to nearest (bit-exact with x86 SSE4.1 at MXCSR round-to-nearest; see README)
#   BLOBS=1         full-feature USE_BLOBS engine instead (for the plugin's .blob exports; <song-dir> is not used)
set -euo pipefail
[[ $# -eq 2 ]] || { echo "usage: $0 <song-dir> <out-dir>" >&2; exit 2; }
WASM="$(cd "$(dirname "$0")" && pwd)"
CORE="$WASM/../64klang3/src/core"
SONG="$(cd "$1" && pwd)"
mkdir -p "$2"; OUT="$(cd "$2" && pwd)"

has_wasm32() { [[ -x "$(command -v "$1" 2>/dev/null)" ]] && "$1" --print-targets 2>/dev/null | grep -q wasm32; }
if [[ -z "${CLANG:-}" ]]; then
  for c in /opt/homebrew/opt/llvm/bin/clang++ /usr/local/opt/llvm/bin/clang++ clang++; do
    if has_wasm32 "$c"; then CLANG=$c; break; fi
  done
fi
[[ -n "${CLANG:-}" ]] || { echo "no clang++ with the wasm32 target (Apple's clang has none; try Homebrew llvm), set CLANG=" >&2; exit 1; }
if [[ -n "${WASM_LD:-}" ]]; then LD=("$WASM_LD")
elif command -v wasm-ld >/dev/null; then LD=(wasm-ld)
elif [[ -x "$(dirname "$CLANG")/wasm-ld" ]]; then LD=("$(dirname "$CLANG")/wasm-ld")
else
  RL=$(ls ~/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld 2>/dev/null | head -1 || true)
  [[ -n "$RL" ]] || { echo "no wasm-ld and no rustup rust-lld, set WASM_LD=" >&2; exit 1; }
  LD=("$RL" -flavor wasm)
fi
HOSTCXX=${HOSTCXX:-c++}

FLAGS=(--target=wasm32 "${OPT:--O3}" -msimd128 -mbulk-memory -mnontrapping-fptoint -ffreestanding -nostdlib -nostdinc++
       -fno-exceptions -fno-rtti -fno-threadsafe-statics -std=c++17 -w -I"$WASM/include" -I"$CORE")
[[ "${NEAREST:-}" == 1 ]] && FLAGS+=(-DK64_CVT_NEAREST)
if [[ "${BLOBS:-}" == 1 ]]; then FLAGS+=(-DUSE_BLOBS); else FLAGS+=(-I"$SONG"); fi

mkdir -p "$OUT/obj"
objs=()
for s in "$CORE/Synth.cpp" "$CORE/SynthNode.cpp" "$CORE/SynthAllocator.cpp" "$CORE/sample_t.cpp" \
         "$WASM/src/runtime.cpp" "$WASM/src/k64w.cpp"; do
  o="$OUT/obj/$(basename "${s%.cpp}").o"
  "$CLANG" "${FLAGS[@]}" -c "$s" -o "$o"
  objs+=("$o")
done
# only sin/cos (used once per FFT) stay undefined: the JS host passes Math.sin / Math.cos
"${LD[@]}" --no-entry --strip-all --gc-sections --allow-undefined-file="$WASM/src/imports.txt" \
  --export=__wasm_call_ctors --export=k64w_heap_bytes -z stack-size=1048576 "${objs[@]}" -o "$OUT/k64.wasm"

if [[ "${BLOBS:-}" != 1 ]]; then
  "$HOSTCXX" -O1 -w -I"$SONG" "$WASM/tools/pack.cpp" -o "$OUT/pack"
  "$OUT/pack" "$OUT/song.k64" >/dev/null
  if command -v python3 >/dev/null && command -v node >/dev/null; then
    python3 "$WASM/tools/compact.py" "$OUT/song.k64" "$OUT/song.k64c" >/dev/null
  fi
fi
for f in "$OUT"/k64.wasm "$OUT"/song.k64 "$OUT"/song.k64c; do [[ -f $f ]] && echo "$(wc -c < "$f" | tr -d ' ') $f"; done; true
