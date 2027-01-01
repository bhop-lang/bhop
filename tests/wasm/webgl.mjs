#!/usr/bin/env node
// Run tests/wasm/webgl.bhop in headless Chrome:
//   node tests/wasm/webgl.mjs webgl.wasm
// $CHROME names the browser. Without one the test is skipped with status 77.
import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';

const web = path.resolve(import.meta.dirname, '../../web');
const wasm = fs.readFileSync(process.argv[2]);
const names = process.env.CHROME ? [process.env.CHROME] : ['google-chrome', 'google-chrome-stable', 'chromium', 'chromium-browser',
  '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome'];
const chrome = names.find((name) => spawnSync(name, ['--version']).status === 0);
if (!chrome) { console.log('skipped: no Chrome; set $CHROME'); process.exit(77); }

// On a canvas of the page, and on an OffscreenCanvas in a worker.
const SCRIPT = `
import { load } from '/bhop.mjs';
import { webgl } from '/webgl.mjs';
export async function run(canvas) {
  let out = '';
  const screen = webgl(canvas, { context: { antialias: false, alpha: true } });
  screen.waits['test.later'] = (ms) => new Promise((resolve) => setTimeout(resolve, Number(ms), BigInt(ms) * 2n));
  const stdout = (s) => {
    out += s;
    // The program waits for the key from here on.
    if (s.includes('holed')) setTimeout(() => screen.key('Space', true), 50);
    if (s.includes('waited')) screen.stop();
  };
  const program = await load(fetch('/test.wasm'), { ...screen, stdout, stderr: (s) => { out += s; } });
  const status = await program.run();
  return out + 'status ' + status;
}
if (typeof document === 'undefined') onmessage = async ({ data }) => { postMessage(await run(data).catch((e) => String(e.stack))); };
`;
const PAGE = `<!DOCTYPE html><canvas id="c" style="width:64px;height:48px"></canvas><script type="module">
import { run } from '/run.mjs';
const finish = (text) => fetch('/done', { method: 'POST', body: text });
try {
  const here = await run(document.getElementById('c'));
  const worker = new Worker('/run.mjs', { type: 'module' });
  const canvas = new OffscreenCanvas(64, 48);
  worker.onmessage = ({ data }) => finish(JSON.stringify([here, data]));
  worker.onerror = (e) => finish(JSON.stringify([here, String(e.message)]));
  worker.postMessage(canvas, [canvas]);
} catch (e) { finish(JSON.stringify([String(e.stack), ''])); }
</script>`;

let finish;
const done = new Promise((resolve) => { finish = resolve; });
const server = http.createServer((request, response) => {
  const send = (type, body) => { response.writeHead(200, { 'content-type': type }); response.end(body); };
  if (request.url === '/') send('text/html', PAGE);
  else if (request.url === '/run.mjs') send('text/javascript', SCRIPT);
  else if (request.url === '/test.wasm') send('application/wasm', wasm);
  else if (request.url === '/done') {
    let body = '';
    request.on('data', (d) => { body += d; }).on('end', () => { send('text/plain', ''); finish(JSON.parse(body)); });
  } else if (/^\/[a-z]+\.mjs$/.test(request.url)) send('text/javascript', fs.readFileSync(path.join(web, request.url)));
  else { response.writeHead(404); response.end(); }
});
await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));

const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'bhop-chrome-'));
const args = ['--headless=new', '--no-first-run', '--force-device-scale-factor=1', '--enable-unsafe-swiftshader', `--user-data-dir=${profile}`];
if (process.env.CI) args.push('--no-sandbox'); // containers and runners often forbid what the sandbox needs
const browser = spawn(chrome, [...args, `http://127.0.0.1:${server.address().port}/`], { stdio: 'ignore' });
const timer = setTimeout(() => finish(['no answer in a minute', '']), 60000);
const results = await done;
clearTimeout(timer);
const gone = new Promise((resolve) => browser.on('exit', resolve));
browser.kill();
await gone;
server.close();
fs.rmSync(profile, { recursive: true, force: true, maxRetries: 5 });

const want = ['missing ok', 'shade ok', 'wide_numbers ok', 'pictured ok', 'holed ok', 'a task gave 7', 'key ok', 'waited for 40', 'stopped ok', 'status 0'].join('\n');
assert.equal(results[0], want, 'on the page');
assert.equal(results[1], want, 'in a worker');
console.log('webgl: page and worker ok');
