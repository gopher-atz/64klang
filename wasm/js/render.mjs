// node wasm/js/render.mjs <k64.wasm> <song.k64|song.k64c> [out.wav] [seconds]
// Renders a song offline with the wasm engine; prints one JSON line (speed, memory, peak, non-finite samples, and the
// sha256 of the interleaved float32 samples, which test/test.sh compares). Writes a float32 WAV when out.wav is given.
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { loadK64, renderSong, wavFloat32 } from './k64.mjs';

const [wasm, pack, out, secs] = process.argv.slice(2);
if (!pack) { console.error('usage: node render.mjs <k64.wasm> <song.k64|song.k64c> [out.wav|-] [seconds]'); process.exit(2); }
const k = await loadK64(readFileSync(wasm));
const r = renderSong(k, readFileSync(pack), undefined, secs ? Math.round(+secs * 44100) : Infinity);
const wav = wavFloat32(r.left, r.right);
let peak = 0, nonFinite = 0, sum = 0;
for (const ch of [r.left, r.right]) for (const v of ch) {
  if (!Number.isFinite(v)) nonFinite++; else { peak = Math.max(peak, Math.abs(v)); sum += v * v; }
}
const s = r.length / r.sampleRate;
console.log(JSON.stringify({ seconds: +s.toFixed(3), renderSeconds: +(r.ms / 1000).toFixed(2), realtime: +(s / (r.ms / 1000)).toFixed(2),
  heapMB: +(r.heapBytes / 1048576).toFixed(1), memoryMB: +(r.memoryBytes / 1048576).toFixed(1), peak: +peak.toFixed(4),
  rmsDb: +(10 * Math.log10(sum / (2 * r.length) || 1e-30)).toFixed(1), nonFinite,
  sha256: createHash('sha256').update(wav.subarray(44)).digest('hex') }));
if (out && out !== '-') writeFileSync(out, wav);
