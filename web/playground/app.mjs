import { supported, hasStackSwitching } from './bhop.mjs';
import { paint } from './highlight.mjs';
import { listen } from './webgl.mjs';

const $ = (id) => document.getElementById(id);
const source = $('source'), output = $('output'), run = $('run');
const OUTPUT_LIMIT = 1_000_000;
let compiler, runner, busy = '', printed = 0;
let badLines = new Set();

// ---- Editor ----

function repaint() {
  $('paint').innerHTML = paint(source.value) + '\n';
  const lines = source.value.split('\n').length;
  $('gutter').innerHTML = Array.from({ length: lines }, (_, i) => (badLines.has(i + 1) ? `<b>${i + 1}</b>` : i + 1)).join('\n');
  scroll();
}
function scroll() {
  $('paint').scrollTop = $('gutter').scrollTop = source.scrollTop;
  $('paint').scrollLeft = source.scrollLeft;
}
function setSource(text) { source.value = text; badLines.clear(); source.scrollTop = 0; repaint(); }
function insert(text) { source.setRangeText(text, source.selectionStart, source.selectionEnd, 'end'); edited(); }
function edited() { badLines.clear(); save(source.value); repaint(); }
function goTo(line, col) {
  const at = source.value.split('\n').slice(0, line - 1).reduce((n, l) => n + l.length + 1, 0) + col - 1;
  source.focus();
  source.setSelectionRange(at, at);
  source.scrollTop = (line - 5) * parseFloat(getComputedStyle(source).lineHeight);
}
function save(text) { try { localStorage.setItem('bhop-source', text); } catch { /* private mode */ } }
function saved() { try { return localStorage.getItem('bhop-source'); } catch { return null; } }

source.addEventListener('input', edited);
source.addEventListener('scroll', scroll);
let leaving = false; // after Escape, Tab moves on instead of indenting
source.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') { leaving = true; return; }
  if (e.key === 'Tab' && !leaving && !e.shiftKey) { e.preventDefault(); insert('    '); }
  if (e.key === 'Enter' && !e.ctrlKey && !e.metaKey) {
    e.preventDefault();
    const line = source.value.slice(0, source.selectionStart).split('\n').at(-1);
    insert('\n' + /^\s*/.exec(line)[0] + (/\{\s*$/.test(line) ? '    ' : ''));
  }
  leaving = false;
});
document.addEventListener('keydown', (e) => {
  if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) { e.preventDefault(); if (!run.disabled) start(); }
});

// ---- Output ----

function status(text, bad = false) { $('status').textContent = text; $('status').classList.toggle('bad', bad); }
function setBusy(what) {
  busy = what;
  document.body.classList.toggle('busy', what === 'compile');
  run.textContent = what ? 'Stop' : 'Run';
  run.classList.toggle('stop', !!what);
  if (!what) $('ask').hidden = true;
}
function clear() { output.textContent = ''; printed = 0; }

/** Append text; positions such as `main.bhop:3:7` become links into the source. */
function print(text, err) {
  const feed = text.lastIndexOf('\f');
  if (feed >= 0) { clear(); text = text.slice(feed + 1); }
  const atEnd = output.scrollTop + output.clientHeight >= output.scrollHeight - 40;
  const span = document.createElement('span');
  if (err) span.className = 'err';
  text.split(/(main\.bhop:\d+:\d+)/).forEach((part, i) => {
    if (i % 2 === 0) { span.append(part); return; }
    const [, line, col] = part.split(':').map(Number);
    const link = document.createElement('button');
    link.type = 'button'; link.textContent = part;
    link.onclick = () => goTo(line, col);
    span.append(link);
  });
  output.append(span);
  printed += text.length;
  if (atEnd) output.scrollTop = output.scrollHeight;
}

// ---- Compile and run ----

const ms = (n) => (n < 950 ? `${Math.round(n)} ms` : `${(n / 1000).toFixed(1)} s`);

function makeCompiler() {
  compiler = new Worker('worker.mjs', { type: 'module' });
  compiler.onmessage = ({ data }) => {
    if (data.type === 'ready') { run.disabled = false; if (!busy) status('Ready.'); }
    if (data.type === 'failed') { setBusy(''); status(`The compiler stopped: ${data.message}`, true); }
    if (data.type === 'built') built(data);
  };
  compiler.onerror = () => { setBusy(''); status('The compiler did not load. Reload the page to try again.', true); };
  compiler.postMessage({ type: 'prepare' });
}

function start() {
  if (busy) { stop('Stopped.'); return; }
  clear();
  $('view').hidden = true;
  setBusy('compile');
  status('Compiling…');
  compiler.postMessage({ type: 'build', source: source.value, opt: Number($('opt').value) });
}

function stop(message, bad) {
  if (busy === 'compile') { compiler.terminate(); run.disabled = true; makeCompiler(); }
  runner?.terminate(); runner = undefined;
  setBusy('');
  status(message, bad);
}

// A canvas can be handed to a worker once, so each run gets a new one. It shows
// when the program turns out to draw.
function makeCanvas() {
  const canvas = document.createElement('canvas');
  canvas.setAttribute('role', 'img');
  canvas.setAttribute('aria-label', 'What the program draws');
  $('view').replaceChildren(canvas);
  return canvas;
}
const resized = new ResizeObserver(([{ target }]) => {
  const { width, height } = target.getBoundingClientRect(), scale = devicePixelRatio || 1;
  if (width > 0) runner?.postMessage({ type: 'resize', width: Math.round(width * scale), height: Math.round(height * scale) });
});
function showCanvas() {
  const canvas = $('view').firstChild;
  $('view').hidden = false;
  resized.disconnect();
  resized.observe(canvas);
  listen(canvas, {
    pointer: (x, y, buttons) => runner?.postMessage({ type: 'pointer', x, y, buttons }),
    key: (name, down) => runner?.postMessage({ type: 'key', name, down }),
  });
}

function built({ ok, output: text, wasm, ms: took }) {
  if (text) print(text, !ok);
  badLines = new Set(ok ? [] : [...text.matchAll(/^main\.bhop:(\d+):/gm)].map((m) => Number(m[1])));
  repaint();
  if (!ok) { setBusy(''); status('It does not compile yet.', true); return; }
  setBusy('run');
  const compiled = `Compiled in ${ms(took)}`;
  status(`${compiled}. Running…`);
  runner = new Worker('worker.mjs', { type: 'module' });
  runner.onmessage = ({ data }) => {
    if (data.type === 'output') {
      for (const { text, err } of data.parts) print(text, err);
      if (printed > OUTPUT_LIMIT) stop('Stopped after a million characters of output.', true);
    }
    if (data.type === 'draws') showCanvas();
    if (data.type === 'ask') { $('ask').hidden = false; $('line').focus(); }
    if (data.type === 'failed') stop(data.message, true);
    if (data.type === 'exit') stop(`${compiled}, ran in ${ms(data.ms)}, exit status ${data.status}.`, data.status !== 0);
  };
  runner.onerror = (e) => stop(`The program could not run: ${e.message ?? 'its worker did not load'}`, true);
  const canvas = makeCanvas().transferControlToOffscreen?.();
  runner.postMessage({ type: 'run', wasm, canvas }, canvas ? [wasm.buffer, canvas] : [wasm.buffer]);
}

function reply(line) { $('ask').hidden = true; runner?.postMessage({ type: 'answer', line }); }
$('ask').addEventListener('submit', (e) => {
  e.preventDefault();
  const line = $('line').value + '\n';
  $('line').value = '';
  print(line);
  reply(line);
});
$('eof').addEventListener('click', () => reply(null));
run.addEventListener('click', start);

// ---- Links and examples ----

const through = async (bytes, stream) => new Uint8Array(await new Response(new Blob([bytes]).stream().pipeThrough(stream)).arrayBuffer());
async function encode(text) {
  const bytes = await through(new TextEncoder().encode(text), new CompressionStream('deflate-raw'));
  return btoa(Array.from(bytes, (b) => String.fromCharCode(b)).join('')).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}
async function decode(code) {
  const bytes = Uint8Array.from(atob(code.replace(/-/g, '+').replace(/_/g, '/')), (c) => c.charCodeAt(0));
  return new TextDecoder().decode(await through(bytes, new DecompressionStream('deflate-raw')));
}
$('share').addEventListener('click', async () => {
  history.replaceState(null, '', '#' + await encode(source.value));
  try { await navigator.clipboard.writeText(location.href); $('share').textContent = 'Copied'; }
  catch { $('share').textContent = 'See address bar'; }
  setTimeout(() => { $('share').textContent = 'Copy link'; }, 2000);
});

const examples = await (await fetch('examples.json')).json();
$('example').append(...examples.map(({ title }, i) => new Option(title, i)));
$('example').addEventListener('change', () => { setSource(examples[$('example').value].source); save(source.value); });

let initial = saved() ?? examples[0].source;
if (location.hash.length > 1) { try { initial = await decode(location.hash.slice(1)); } catch { status('The link is damaged.', true); } }
$('example').selectedIndex = examples.findIndex((e) => e.source === initial);
setSource(initial);

if (!supported()) status('This browser cannot run 64-bit WebAssembly memory. Try a current Chrome, Edge or Firefox.', true);
else {
  makeCompiler();
  if (!hasStackSwitching()) print('This browser lacks WebAssembly stack switching: programs run, but tasks that wait for each other and typed input do not work.\n', true);
}
