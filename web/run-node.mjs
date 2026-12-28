#!/usr/bin/env node
// Run a wasm64 module with the real files, arguments, environment and streams:
//   node web/run-node.mjs app.wasm [args...]
// As in a browser, a task gets about 1 MB for its calls. For programs that
// recurse deeply give node --stack-size=131072 and
// --wasm-stack-switching-stack-size=131072 (KiB).
import fs from 'node:fs';
import path from 'node:path';
import { load } from './bhop.mjs';
import { O } from './memfs.mjs';


/** The operations of `MemFs` on the real file system. */
class NodeFs {
  open(p, flags, mode) {
    // The module has the numbers of Linux on x86-64. Every host has its own.
    let real = [fs.constants.O_RDONLY, fs.constants.O_WRONLY, fs.constants.O_RDWR][flags & 3];
    for (const name of ['CREAT', 'EXCL', 'TRUNC', 'APPEND', 'DIRECTORY', 'NOFOLLOW']) {
      if (flags & O[name]) real |= fs.constants[`O_${name}`] ?? 0;
    }
    const fd = fs.openSync(p, real, mode);
    return {
      path: process.platform === 'linux' ? `/proc/self/fd/${fd}` : p, // stays right if the directory is renamed
      read: (into, pos) => fs.readSync(fd, into, 0, into.length, pos),
      write: (from, pos) => fs.writeSync(fd, from, 0, from.length, pos ?? null),
      truncate: (n) => fs.ftruncateSync(fd, n),
      stat: () => this.#stat(fs.fstatSync(fd, { bigint: true })),
      close: () => fs.closeSync(fd),
    };
  }
  #stat(s) { return { mode: Number(s.mode), size: s.size, mtimeNs: s.mtimeNs, ino: s.ino }; }
  stat(p, follow) { return this.#stat((follow ? fs.statSync : fs.lstatSync)(p, { bigint: true })); }
  mkdir(p, mode) { fs.mkdirSync(p, { mode }); }
  unlink(p) { fs.unlinkSync(p); }
  rmdir(p) { fs.rmdirSync(p); }
  rename(a, b) { fs.renameSync(a, b); }
  readlink(p) { return fs.readlinkSync(p); }
  realpath(p) { return fs.realpathSync.native(p); }
  readdir(p) {
    return fs.readdirSync(p, { withFileTypes: true })
      .map((e) => ({ name: e.name, kind: e.isDirectory() ? 'dir' : e.isSymbolicLink() ? 'link' : 'file' }));
  }
}

const writeAll = (fd) => (bytes) => {
  for (let at = 0; at < bytes.length;) {
    try { at += fs.writeSync(fd, bytes, at); } catch (e) { if (e.code !== 'EAGAIN') throw e; }
  }
};
const readStdin = (max) => {
  const b = Buffer.alloc(max);
  try { const n = fs.readSync(0, b, 0, max, null); return n ? b.subarray(0, n) : null; }
  catch (e) { if (e.code === 'EOF' || e.code === 'EAGAIN') return null; throw e; }
};

const [, , file, ...args] = process.argv;
if (!file) { console.error('usage: run-node.mjs <module.wasm> [args...]'); process.exit(2); }
if (process.env.BHOP_WASM_TRACE) Error.stackTraceLimit = 50;
try {
  const program = await load(fs.readFileSync(file), {
    program: path.resolve(file), args, env: process.env, cwd: process.cwd(), fs: new NodeFs(),
    stdin: readStdin, stdoutBytes: writeAll(1), stderrBytes: writeAll(2),
    stackSwitching: process.env.BHOP_WASM_NO_JSPI ? false : undefined,
  });
  // Let Node end by itself. On ARM64, process.exit() right after a short program
  // sometimes waits forever for one of Node's own threads (seen with 24.22).
  process.exitCode = await program.run();
} catch (e) {
  console.error(e.stack ?? String(e));
  process.exitCode = 70;
}
