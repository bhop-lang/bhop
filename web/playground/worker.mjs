// Compiles or runs a program away from the page, so that either can be stopped.

import { Compiler, download } from './compiler.mjs';
import { compile, load } from './bhop.mjs';
import { webgl } from './webgl.mjs';

let compiler;

const text = async (url) => JSON.parse(new TextDecoder().decode(await download(url)));

const handlers = {
  async prepare() {
    compiler = await Compiler.create({ wasm: download('bhopc.wasm.gz'), library: text('library.json.gz') });
    postMessage({ type: 'ready' });
  },
  async build({ source, opt }) {
    const start = performance.now();
    const { ok, output, wasm } = await compiler.build(source, { opt });
    postMessage({ type: 'built', ok, output, wasm, ms: performance.now() - start });
  },
  async run({ wasm, canvas }) {
    // Batch the output: a message per write would drown the page.
    let batch = [], last = 0, timer;
    const flush = () => {
      clearTimeout(timer); timer = undefined; last = performance.now();
      if (batch.length) postMessage({ type: 'output', parts: batch });
      batch = [];
    };
    const sink = (err) => (s) => {
      const top = batch.at(-1);
      if (top?.err === err) top.text += s; else batch.push({ err, text: s });
      if (performance.now() - last > 30) flush(); else timer ??= setTimeout(flush, 30);
    };
    const stdin = () => { flush(); postMessage({ type: 'ask' }); return new Promise((resolve) => { answer = resolve; }); };
    const start = performance.now();
    let status;
    try {
      const module = await compile(wasm);
      let drawing = {};
      if (WebAssembly.Module.imports(module).some(({ name }) => /^gl[A-Z]/.test(name))) {
        if (!canvas) throw new Error('this browser cannot draw outside of a page: it has no OffscreenCanvas');
        screen = drawing = webgl(canvas);
        // The canvas gets its size when the page shows it.
        await new Promise((resolve) => { sized = resolve; postMessage({ type: 'draws' }); });
      }
      const program = await load(module, { ...drawing, stdout: sink(false), stderr: sink(true), stdin });
      status = await program.run();
    } finally { flush(); }
    postMessage({ type: 'exit', status, ms: performance.now() - start });
  },
  resize({ width, height }) { screen?.resize(width, height); sized?.(); },
  pointer({ x, y, buttons }) { screen?.pointer(x, y, buttons); },
  key({ name, down }) { screen?.key(name, down); },
  answer({ line }) { const give = answer; answer = undefined; give?.(line); },
};
let answer, screen, sized;

onmessage = async ({ data }) => {
  try { await handlers[data.type](data); }
  catch (e) { postMessage({ type: 'failed', message: String(e?.message ?? e) }); }
};
