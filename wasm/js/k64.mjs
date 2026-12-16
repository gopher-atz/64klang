// 64klang in WebAssembly: loader, offline renderer and song-pack helpers. Works in browsers, workers and node.
//
//   const k = await loadK64(wasmBytes);                  // k64.wasm from wasm/build.sh
//   const r = renderSong(k, packBytes, onProgress);      // song.k64 or song.k64c -> { left, right, length, ... }
//
// For playback while rendering, use player.mjs (a worker renders, an AudioWorklet plays).

export const SAMPLE_RATE = 44100;

// Instantiates k64.wasm. Its only imports are sin and cos (used once per FFT); everything else is inside the module.
export async function loadK64(wasmBytes) {
  const { instance } = await WebAssembly.instantiate(wasmBytes, { env: { sin: Math.sin, cos: Math.cos } });
  instance.exports.__wasm_call_ctors();
  return instance.exports;
}

// The compact pack ("K64C", tools/compact.py: event times as varint row deltas) -> the engine's pack ("K64S": 24-bit frame
// numbers in three byte planes, the stream delta-coded byte by byte). A "K64S" pack is returned unchanged.
export function expandK64(bytes) {
  const K = new Uint8Array(bytes);
  const tag = String.fromCharCode(...K.subarray(0, 4));
  if (tag === 'K64S') return K;
  if (tag !== 'K64C') throw new Error('not a 64klang song pack');
  const dv = new DataView(K.buffer, K.byteOffset, K.byteLength);
  const patchBytes = dv.getUint32(16, true), S = 24 + patchBytes;
  const frame = dv.getUint32(S + 8, true), F = dv.getFloat32(S + 12, true) / frame;
  const raw = [], put = (a) => { for (const x of a) raw.push(x); };
  let p = S + 16;
  for (;;) {
    const info = dv.getUint32(p, true);
    if (info === 0xffffffff) break;
    put(K.subarray(p, p + 4)); p += 4;
    const n = info & 0xffff, t = [];
    for (let i = 0, row = 0; i < n; i++) {
      let d = 0, s = 0, c;
      do { c = K[p++]; d += (c & 127) * 2 ** s; s += 7; } while (c & 128);
      row += d;
      t.push(Math.floor(row * F + 0.5));
    }
    for (const sh of [0, 8, 16]) for (const x of t) raw.push((x >> sh) & 255);
    const m = ((info >> 24) & 15) === 1 ? 2 * n : n;   // note on: values + velocities
    put(K.subarray(p, p + m)); p += m;
  }
  const songBytes = 16 + raw.length + 4;
  const O = new Uint8Array(S + songBytes), ov = new DataView(O.buffer);
  O.set(K.subarray(0, S));
  O.set([75, 54, 52, 83]);                            // "K64S"
  ov.setUint32(20, songBytes, true);
  O.set(K.subarray(S, S + 12), S);                    // BPM, length, frame size
  ov.setUint32(S + 12, raw.length, true);
  for (let i = 0, last = 0; i < raw.length; i++) { O[S + 16 + i] = (raw[i] - last) & 255; last = raw[i]; }
  O.fill(255, S + 16 + raw.length);
  return O;
}

// Copies a pack into the engine and initialises it. Returns { length (samples), frame (samples per event frame) }.
export function initSong(k, packBytes) {
  const pack = expandK64(packBytes);
  const dv = new DataView(pack.buffer, pack.byteOffset, pack.byteLength);
  const [c1, c2, max, patchBytes, songBytes] = [4, 8, 12, 16, 20].map((o) => dv.getUint32(o, true));
  const patchPtr = k.k64w_alloc(patchBytes), songPtr = k.k64w_alloc(songBytes);
  new Uint8Array(k.memory.buffer, patchPtr, patchBytes).set(pack.subarray(24, 24 + patchBytes));
  new Uint8Array(k.memory.buffer, songPtr, songBytes).set(pack.subarray(24 + patchBytes, 24 + patchBytes + songBytes));
  const length = k.k64w_init(patchPtr, c1, c2, max, songPtr);
  return { length, frame: k.k64w_frame_size() };
}

// Renders a song (or its first maxSamples). Returns planar Float32Arrays; onProgress(fraction) after every chunk.
export function renderSong(k, packBytes, onProgress = () => {}, maxSamples = Infinity, chunkFrames = 256) {
  const t0 = performance.now();
  const { length: full, frame } = initSong(k, packBytes);
  const length = Math.min(full, maxSamples);
  const scratch = k.k64w_alloc(chunkFrames * frame * 2 * 4);
  const left = new Float32Array(length), right = new Float32Array(length);
  let pos = 0;
  while (pos < length) {
    const n = k.k64w_render(scratch, chunkFrames);
    if (!n) break;
    const buf = new Float32Array(k.memory.buffer, scratch, n * 2);   // a fresh view: memory may have grown
    const take = Math.min(n, length - pos);
    for (let i = 0; i < take; i++) { left[pos + i] = buf[2 * i]; right[pos + i] = buf[2 * i + 1]; }
    pos += take;
    onProgress(pos / length);
  }
  return { left, right, length, sampleRate: SAMPLE_RATE, ms: performance.now() - t0,
    heapBytes: k.k64w_heap_bytes(), memoryBytes: k.memory.buffer.byteLength };
}

// Interleaved float32 stereo WAV (format 3), the layout of the upstream player's exemusic.wav.
export function wavFloat32(left, right, sampleRate = SAMPLE_RATE) {
  const n = left.length, bytes = n * 8;
  const out = new ArrayBuffer(44 + bytes), dv = new DataView(out);
  const str = (o, s) => [...s].forEach((c, i) => dv.setUint8(o + i, c.charCodeAt(0)));
  str(0, 'RIFF'); dv.setUint32(4, 36 + bytes, true); str(8, 'WAVE'); str(12, 'fmt ');
  dv.setUint32(16, 16, true); dv.setUint16(20, 3, true); dv.setUint16(22, 2, true);
  dv.setUint32(24, sampleRate, true); dv.setUint32(28, sampleRate * 8, true);
  dv.setUint16(32, 8, true); dv.setUint16(34, 32, true); str(36, 'data'); dv.setUint32(40, bytes, true);
  const f = new Float32Array(out, 44);
  for (let i = 0; i < n; i++) { f[2 * i] = left[i]; f[2 * i + 1] = right[i]; }
  return new Uint8Array(out);
}
