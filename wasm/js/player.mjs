// Streaming player for 64klang songs in the browser: a worker renders the song ahead of the playhead (k64-worker.mjs),
// an AudioWorklet plays the rendered chunks. Playback can start long before the whole song is rendered.
//
//   const player = await createK64Player({ wasm: 'k64.wasm', pack: 'song.k64c' });
//   await player.ready;           // enough is rendered that playback will not catch up with the renderer
//   button.onclick = () => player.play();
//
// Options: wasm, pack (URL or ArrayBuffer); context (an AudioContext; default: a new one at 44100 Hz, the engine's rate,
// so no resampling; another rate is resampled linearly in the worklet); chunkSeconds (render chunk, default 0.5);
// margin (default 0.85: ready when the rest is predicted to finish rendering within 85 % of the song's length).
// The player: ready (Promise), play(), pause(), currentTime (s), duration (s), rendered (s), speed (x realtime),
// done (whole song rendered; ready rejects if rendering fails), underruns (output quanta played as silence because rendering fell behind),
// onprogress (called per rendered chunk), onended, onerror.

const SR = 44100;

// The output: a queue of planar chunks, read with a fractional step when the context does not run at 44100 Hz.
const WORKLET = `
class K64Output extends AudioWorkletProcessor {
  constructor() {
    super();
    this.q = []; this.off = 0; this.frac = 0; this.step = ${SR} / sampleRate;
    this.playing = false; this.done = false; this.played = 0; this.underruns = 0; this.tick = 0;
    this.port.onmessage = ({ data }) => {
      if (data.chunk) this.q.push(data.chunk);
      if ('playing' in data) this.playing = data.playing;
      if (data.done) this.done = true;
    };
  }
  process(inputs, outputs) {
    const out = outputs[0], L = out[0], R = out[1] || out[0];
    if (!this.playing) return true;
    let starved = false;
    for (let i = 0; i < L.length; i++) {
      const c = this.q[0];
      if (!c) { starved = !this.done; L[i] = R[i] = 0; continue; }
      let l = c.left[this.off], r = c.right[this.off];
      if (this.frac) {
        const last = this.off + 1 >= c.left.length, n = last ? this.q[1] : c, j = last ? 0 : this.off + 1;
        if (n) { l += (n.left[j] - l) * this.frac; r += (n.right[j] - r) * this.frac; }
      }
      L[i] = l; R[i] = r;
      this.frac += this.step;
      const adv = Math.floor(this.frac);
      this.frac -= adv; this.off += adv; this.played += adv;
      while (this.q[0] && this.off >= this.q[0].left.length) { this.off -= this.q[0].left.length; this.q.shift(); }
    }
    if (starved) this.underruns++;
    if (++this.tick % 8 === 0 || (this.done && !this.q.length)) {
      this.port.postMessage({ played: this.played, underruns: this.underruns, ended: this.done && !this.q.length });
      if (this.done && !this.q.length) this.playing = false;
    }
    return true;
  }
}
registerProcessor('k64-output', K64Output);
`;

const bytes = async (x) => (typeof x === 'string' || x instanceof URL ? (await fetch(x)).arrayBuffer() : x);

export async function createK64Player({ wasm, pack, context, chunkSeconds = 0.5, margin = 0.85 } = {}) {
  const ctx = context || new AudioContext({ sampleRate: SR });
  const url = URL.createObjectURL(new Blob([WORKLET], { type: 'text/javascript' }));
  await ctx.audioWorklet.addModule(url);
  URL.revokeObjectURL(url);
  const node = new AudioWorkletNode(ctx, 'k64-output', { numberOfInputs: 0, outputChannelCount: [2] });
  node.connect(ctx.destination);

  const [w, p] = await Promise.all([bytes(wasm), bytes(pack)]);
  const worker = new Worker(new URL('./k64-worker.mjs', import.meta.url), { type: 'module' });
  let length = 0, pos = 0, ms = 0, played = 0, release, fail;
  const player = {
    context: ctx, node, worker, done: false, underruns: 0,
    onprogress: null, onended: null, onerror: null,
    get duration() { return length / SR; },
    get rendered() { return pos / SR; },
    get speed() { return ms ? (pos / SR) / (ms / 1000) : 0; },
    get currentTime() { return played / SR; },
    ready: new Promise((r, j) => { release = r; fail = j; }),
    async play() { await ctx.resume(); node.port.postMessage({ playing: true }); },
    pause() { node.port.postMessage({ playing: false }); },
  };
  // enough rendered: all of it, or two chunks and the rest (at the speed so far) done within `margin` of the song's length
  const enough = () => player.done || (pos >= 2 * chunkSeconds * SR && (length - pos) / (pos / (ms / 1000)) <= margin * length / SR);
  worker.onmessage = ({ data: m }) => {
    if (m.type === 'start') length = m.length;
    if (m.type === 'chunk') {
      pos = m.pos; ms = m.ms;
      node.port.postMessage({ chunk: { left: m.left, right: m.right } }, [m.left.buffer, m.right.buffer]);
      player.onprogress?.(player);
    }
    if (m.type === 'done') { pos = m.pos; ms = m.ms; player.done = true; node.port.postMessage({ done: true }); worker.terminate(); }
    if (m.type === 'error') { const e = new Error(m.message); player.onerror?.(e); fail(e); return; }
    if (enough()) release();
  };
  node.port.onmessage = ({ data }) => {
    played = data.played; player.underruns = data.underruns;
    if (data.ended) player.onended?.(player);
  };
  worker.postMessage({ wasm: w, pack: p, chunk: Math.round(chunkSeconds * SR) });
  return player;
}
