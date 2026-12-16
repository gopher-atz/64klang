// Optional browser check: serves wasm/, opens example/index.html in headless Chrome, waits until the player is ready,
// plays the song to the end and checks that the streaming playback had no underruns.
// node wasm/test/browser-check.mjs [song-dir under wasm/build, default demo] [AudioContext rate, default 44100]
// Needs puppeteer-core (PUPPETEER_CORE=<path to puppeteer-core.js, or its package name>) and Chrome (CHROME=<binary>).
import http from 'node:http'; import fs from 'node:fs'; import path from 'node:path';

const pc = process.env.PUPPETEER_CORE || 'puppeteer-core';
const { default: puppeteer } = await import(pc);
const chrome = process.env.CHROME || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const root = new URL('..', import.meta.url).pathname;
const song = process.argv[2] || 'demo', rate = process.argv[3] || '';
const types = { '.html': 'text/html', '.mjs': 'text/javascript', '.js': 'text/javascript', '.wasm': 'application/wasm' };
const server = http.createServer((req, res) => {
  const p = path.join(root, decodeURIComponent(new URL(req.url, 'http://x').pathname));
  if (!p.startsWith(root) || !fs.existsSync(p) || fs.statSync(p).isDirectory()) { res.writeHead(404); return res.end(); }
  res.writeHead(200, { 'content-type': types[path.extname(p)] || 'application/octet-stream' });
  fs.createReadStream(p).pipe(res);
});
await new Promise((r) => server.listen(0, '127.0.0.1', r));
const browser = await puppeteer.launch({ executablePath: chrome, headless: true,
  protocolTimeout: 40 * 60 * 1000, args: ['--autoplay-policy=no-user-gesture-required'] });   // long songs: the wait outlives the 180 s default
let ok = false;
try {
  const page = await browser.newPage();
  page.on('pageerror', (e) => console.error('[page error]', e.message));
  const t0 = Date.now();
  await page.goto(`http://127.0.0.1:${server.address().port}/example/index.html?song=${song}&rate=${rate}`);
  await page.waitForFunction('window.k64player', { timeout: 10 * 60 * 1000, polling: 100 });
  const readyAfter = (Date.now() - t0) / 1000;
  await page.click('#play');
  await page.waitForFunction('k64player.done && k64player.currentTime >= k64player.duration - 0.01',
    { timeout: 30 * 60 * 1000, polling: 250 });
  const r = await page.evaluate(() => ({ duration: k64player.duration, played: k64player.currentTime, speed: k64player.speed,
    underruns: k64player.underruns, rate: k64player.context.sampleRate }));
  ok = r.underruns === 0 && Math.abs(r.played - r.duration) < 0.05;
  console.log(JSON.stringify({ song, readyAfterSeconds: +readyAfter.toFixed(2), ...r, speed: +r.speed.toFixed(2), ok }));
} finally { await browser.close(); server.close(); }
process.exit(ok ? 0 : 1);
