#!/usr/bin/env bash
# wasm/test/test.sh: builds the wasm engine for two songs and checks its output.
#   1. the committed demo song is what example/make-demo.py generates (k64gen is deterministic)
#   2. builds: the demo and upstream's example song (64klang3/player), each in the shipped build and the NEAREST build
#   3. the compact pack renders the same samples as the engine's pack
#   4. x86 equivalence: the NEAREST wasm build renders bit-identical samples to the engine compiled natively for x86_64
#      SSE4.1 (MXCSR at round-to-nearest, no FTZ/DAZ); control: the shipped (truncating) build must differ from it on the
#      upstream song, so the comparison can tell the two apart. Needs an x86_64 host or Rosetta 2; skipped otherwise.
#   5. reference hashes: every render matches test/reference.json (UPDATE=1 rewrites it)
#   6. smoke: no NaN/Inf, the demo is audible and has its full length
# UPSTREAM_SECONDS (default 60) limits the upstream song's renders (the whole song is 278.5 s).
set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1
W="$(cd "$(dirname "$0")/.." && pwd)"; R="$W/.."; B="$W/build/test"; CORE="$R/64klang3/src/core"
SECS=${UPSTREAM_SECONDS:-60}
REF="$W/test/reference.json"
mkdir -p "$B"
fail=0
ok()  { echo "ok    $*"; }
bad() { echo "FAIL  $*"; fail=1; }
field() { node -e 'const o = JSON.parse(process.argv[1]); console.log(o[process.argv[2]])' "$1" "$2"; }

# 1. the committed demo matches its generator
python3 "$W/example/make-demo.py" "$B/demo-gen" >/dev/null
if diff -q "$B/demo-gen/64k2Patch.h" "$W/example/demo/64k2Patch.h" >/dev/null && diff -q "$B/demo-gen/64k2Song.h" "$W/example/demo/64k2Song.h" >/dev/null
then ok "example/demo is what make-demo.py generates"; else bad "example/demo differs from make-demo.py's output (rerun it)"; fi

# 2. builds
"$W/build.sh" "$W/example/demo" "$B/demo" >/dev/null
NEAREST=1 "$W/build.sh" "$W/example/demo" "$B/demo-nearest" >/dev/null
"$W/build.sh" "$R/64klang3/player" "$B/upstream" >/dev/null
NEAREST=1 "$W/build.sh" "$R/64klang3/player" "$B/upstream-nearest" >/dev/null
ok "built: demo $(wc -c < "$B/demo/k64.wasm") B wasm + $(wc -c < "$B/demo/song.k64c") B pack; upstream example $(wc -c < "$B/upstream/k64.wasm") B + $(wc -c < "$B/upstream/song.k64c") B"

# renders: name -> JSON line in $B/<name>.json (bash 3 has no associative arrays)
render() { node "$W/js/render.mjs" "$B/$2/k64.wasm" "$B/$2/$3" - ${4:-} > "$B/$1.json"; }
res() { cat "$B/$1.json"; }
render demo demo song.k64
render demo-compact demo song.k64c
render demo-nearest demo-nearest song.k64
render upstream upstream song.k64 "$SECS"
render upstream-compact upstream song.k64c "$SECS"
render upstream-nearest upstream-nearest song.k64 "$SECS"
sha() { field "$(res $1)" sha256; }

# 3. compact pack
[[ $(sha demo) == $(sha demo-compact) ]] && ok "demo: compact pack renders the same samples" || bad "demo: compact pack renders differently"
[[ $(sha upstream) == $(sha upstream-compact) ]] && ok "upstream: compact pack renders the same samples" || bad "upstream: compact pack renders differently"

# 4. x86 equivalence
RUN=()
if [[ $(uname -m) == x86_64 ]]; then RUN=()
elif [[ $(uname -s) == Darwin ]] && arch -x86_64 /usr/bin/true 2>/dev/null; then RUN=(arch -x86_64)
else RUN=(none); fi
if [[ "${RUN[*]:-}" == none ]]; then
  echo "skip  x86 equivalence: no x86_64 host and no Rosetta 2 (the reference hashes below still pin the output)"
else
  CXX86=(${HOSTCXX:-c++}); [[ $(uname -s) == Darwin ]] && CXX86=(/usr/bin/clang++ -arch x86_64)
  x86() {   # name song-dir seconds
    "${CXX86[@]}" -msse4.1 -O2 -std=c++17 -w -I"$CORE" -I"$2" "$W/test/native-ref.cpp" "$CORE/Synth.cpp" "$CORE/SynthNode.cpp" \
      "$CORE/SynthAllocator.cpp" "$CORE/sample_t.cpp" -o "$B/native-$1"
    ${RUN[@]+"${RUN[@]}"} "$B/native-$1" "$B/native-$1.raw" "$3"
    shasum -a 256 "$B/native-$1.raw" | cut -d' ' -f1
  }
  X=$(x86 upstream "$R/64klang3/player" "$SECS")
  [[ $X == $(sha upstream-nearest) ]] && ok "upstream ${SECS} s: wasm NEAREST == native x86_64 SSE4.1, bit for bit ($X)" \
    || bad "upstream: wasm NEAREST differs from native x86_64 ($X vs $(sha upstream-nearest))"
  [[ $X != $(sha upstream) ]] && ok "control: the shipped (truncating) build differs from the x86 round-to-nearest render" \
    || bad "control: shipped build equals the round-to-nearest render, the comparison cannot tell rounding modes apart"
  DLEN=$(field "$(res demo)" seconds)
  X=$(x86 demo "$W/example/demo" 999)
  [[ $X == $(sha demo-nearest) ]] && ok "demo ${DLEN} s: wasm NEAREST == native x86_64 SSE4.1, bit for bit" \
    || bad "demo: wasm NEAREST differs from native x86_64"
fi

# 5. reference hashes
if [[ "${UPDATE:-}" == 1 ]]; then
  node -e 'const [f, ...kv] = process.argv.slice(1); const o = {}; for (let i = 0; i < kv.length; i += 2) o[kv[i]] = kv[i + 1];
    require("fs").writeFileSync(f, JSON.stringify({ upstreamSeconds: +o.seconds, sha256: (({ seconds, ...h }) => h)(o) }, null, 2) + "\n")' \
    "$REF" seconds "$SECS" demo "$(sha demo)" demo-nearest "$(sha demo-nearest)" upstream "$(sha upstream)" upstream-nearest "$(sha upstream-nearest)"
  echo "wrote $REF"
else
  for n in demo demo-nearest upstream upstream-nearest; do
    want=$(node -e 'const r = require(process.argv[1]); if (r.upstreamSeconds != process.argv[3]) console.log("-"); else console.log(r.sha256[process.argv[2]])' "$REF" "$n" "$SECS")
    if [[ $want == - ]]; then echo "skip  reference $n: reference.json is for another UPSTREAM_SECONDS"
    elif [[ $want == $(sha $n) ]]; then ok "reference hash: $n"
    else bad "reference hash: $n is $(sha $n), reference.json has $want"; fi
  done
fi

# 6. smoke
for n in demo upstream; do
  [[ $(field "$(res $n)" nonFinite) == 0 ]] && ok "$n: no NaN/Inf" || bad "$n: non-finite samples"
done
node -e 'const r = JSON.parse(process.argv[1]); process.exit(r.peak > 0.3 && r.peak <= 1 && r.rmsDb > -30 && Math.abs(r.seconds - 19.355) < 0.01 ? 0 : 1)' "$(res demo)" \
  && ok "demo: $(field "$(res demo)" seconds) s, peak $(field "$(res demo)" peak), RMS $(field "$(res demo)" rmsDb) dB" \
  || bad "demo smoke: $(res demo)"
echo "speed (node): demo $(field "$(res demo)" realtime)x realtime, upstream first ${SECS} s $(field "$(res upstream)" realtime)x"

[[ $fail == 0 ]] && echo PASS || echo FAIL
exit $fail
