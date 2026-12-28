// The compiler itself as a wasm64 module: source text in, wasm64 module out.
//
//   const compiler = await Compiler.create({ wasm: download('bhopc.wasm.gz'), library: files });
//   const { ok, wasm, output } = await compiler.build('pub fn main() { ... }');
//
// `library` maps paths such as `lib/std/io/io.bhop` to their text.

import { compile, load, MemFs } from './bhop.mjs';

/** Fetch a file that may be gzipped, whether or not the server undid that. */
export async function download(url) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`${url}: HTTP ${response.status}`);
  const bytes = new Uint8Array(await response.arrayBuffer());
  if (bytes[0] !== 0x1f || bytes[1] !== 0x8b) return bytes;
  return new Uint8Array(await new Response(new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'))).arrayBuffer());
}

export class Compiler {
  constructor(module, library) { this.module = module; this.library = library; }

  static async create({ wasm, library }) {
    const [module, files] = await Promise.all([compile(wasm), library]);
    return new Compiler(module, files);
  }

  /** Run the compiler's command line on a fresh file system holding the library and `files`. */
  async command(args, files = {}, { fs = this.#fs(files), ...options } = {}) {
    let output = '';
    const add = (text) => { output += text; };
    const program = await load(this.module, {
      program: '/bhop/bhopc', args, cwd: '/bhop', fs, env: { HOME: '/home', NO_COLOR: '1' }, stdout: add, stderr: add, ...options,
    });
    const status = await program.run();
    return { status, output, fs };
  }

  #fs(files) {
    const fs = new MemFs();
    for (const [path, text] of Object.entries(this.library)) fs.writeFile(`/bhop/${path}`, text);
    for (const [path, text] of Object.entries(files)) fs.writeFile(`/bhop/${path}`, text);
    return fs;
  }

  /** Compile one source file. */
  async build(source, { opt = 1, name = 'main.bhop' } = {}) {
    const { status, output, fs } = await this.command(
      ['build', `--opt=${opt}`, '--target=wasm64-web', name, '-o', 'out.wasm'], { [name]: source });
    return { ok: status === 0, status, output, wasm: status === 0 ? fs.readFile('/bhop/out.wasm') : undefined };
  }
}
