// Module worker for player.mjs: renders a song with the wasm engine and posts it in chunks as it goes.
// In:  { wasm: ArrayBuffer, pack: ArrayBuffer, chunk: samples per chunk }
// Out: { type: 'start', length }, then { type: 'chunk', left, right, pos, ms } (planar Float32Arrays, transferred),
//      then { type: 'done', pos, ms }, or { type: 'error', message }.
import { loadK64, initSong } from './k64.mjs';

onmessage = async ({ data: { wasm, pack, chunk } }) => {
  try {
    const k = await loadK64(wasm);
    const t0 = performance.now();
    const { length, frame } = initSong(k, pack);
    postMessage({ type: 'start', length });
    const frames = Math.max(1, Math.round(chunk / frame));
    const scratch = k.k64w_alloc(frames * frame * 2 * 4);
    let pos = 0;
    while (pos < length) {
      const n = k.k64w_render(scratch, frames);
      if (!n) break;
      const take = Math.min(n, length - pos);
      const f = new Float32Array(k.memory.buffer, scratch, n * 2);     // a fresh view: memory may have grown
      const left = new Float32Array(take), right = new Float32Array(take);
      for (let i = 0; i < take; i++) { left[i] = f[2 * i]; right[i] = f[2 * i + 1]; }
      pos += take;
      postMessage({ type: 'chunk', left, right, pos, ms: performance.now() - t0 }, [left.buffer, right.buffer]);
    }
    postMessage({ type: 'done', pos, ms: performance.now() - t0 });
  } catch (e) {
    postMessage({ type: 'error', message: String(e && e.message || e) });
  }
};
