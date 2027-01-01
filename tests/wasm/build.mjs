#!/usr/bin/env node
// What the compiler refuses to build for wasm64, and programs run on the real
// file system: node tests/wasm/build.mjs build/bhopc
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { after, test } from 'node:test';

const compiler = path.resolve(process.argv[2]);
const runner = path.resolve(import.meta.dirname, '../../web/run-node.mjs');
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'bhop-wasm-'));
after(() => fs.rmSync(root, { recursive: true }));

let count = 0;
function build(files, ...args) {
  const dir = path.join(root, String(count++));
  fs.mkdirSync(dir);
  for (const [name, text] of Object.entries(files)) {
    fs.mkdirSync(path.dirname(path.join(dir, name)), { recursive: true });
    fs.writeFileSync(path.join(dir, name), text);
  }
  const out = path.join(dir, 'out.wasm');
  const flags = args.includes('--emit-obj') ? args : ['-o', out, ...args];
  const r = spawnSync(compiler, ['build', '--target=wasm64-web', 'main.bhop', ...flags], { cwd: dir, encoding: 'utf8' });
  return { dir, out, status: r.status, text: r.stdout + r.stderr };
}
const refused = (what, r) => { assert.notEqual(r.status, 0, 'it was built'); assert.match(r.text, what); assert.ok(!fs.existsSync(r.out)); };
const MAIN = { 'main.bhop': 'pub fn main() {}\n' };

test('names that the module already exports', () => {
  for (const name of ['memory', 'table', '__stack_pointer', '__stack_limit', 'malloc', 'bhop_wasm_thread_main']) {
    refused(new RegExp(`'${name}'; give the @export another name`), build({ 'main.bhop': `@export("${name}") pub fn f(x: i32) i32 { return x; }\npub fn main() {}\n` }));
  }
});

test('calls that disagree about an import', () => {
  refused(/'host_f'.*other types/, build({
    'main.bhop': 'import "lib/other";\nextern fn host_f(x: i64) i64;\npub fn main() { _ = unsafe { host_f(1) }; _ = other.g(); }\n',
    'lib/other/other.bhop': 'extern fn host_f(x: f64) i64;\npub fn g() i64 { return unsafe { host_f(1.0) }; }\n',
  }));
});

test('what only native targets have', () => {
  fs.writeFileSync(path.join(root, 'x.c'), 'int x;\n');
  refused(/BunnyHopper code only/, build(MAIN, path.join(root, 'x.c')));
  refused(/BunnyHopper code only/, build(MAIN, '-lm'));
  refused(/--no-simd/, build(MAIN, '--no-simd'));
  refused(/object files/, build(MAIN, '--emit-obj', 'x.o'));
  refused(/no device kernels but the shaders of gles/, build({ ...MAIN, 'bhop.manifest': 'kernel ptx shade\n' }));
  refused(/device kernels/, build(MAIN, '--kernel-target=ptx'));
  refused(/freestanding/, build(MAIN, '--freestanding', '--emit-obj', 'x.o'));
});

test('files opened for appending keep what they hold', () => {
  const r = build({ 'log': 'one\n', 'main.bhop': `import "std/fs";
import "std/io";
pub fn main() void ! io.IoError {
    var f = try fs.open("log", .{ append = true });
    try f.write_all("two\\n".as_bytes());
    try fs.write("new", "made".as_bytes());
}
` });
  assert.equal(r.status, 0, r.text);
  const ran = spawnSync(process.execPath, [runner, r.out], { cwd: r.dir, encoding: 'utf8' });
  assert.equal(ran.status, 0, ran.stdout + ran.stderr);
  assert.equal(fs.readFileSync(path.join(r.dir, 'log'), 'utf8'), 'one\ntwo\n');
  assert.equal(fs.readFileSync(path.join(r.dir, 'new'), 'utf8'), 'made');
});
