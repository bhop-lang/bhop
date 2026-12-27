#!/usr/bin/env node
// Tests of the JavaScript host in web/: node tests/wasm/host.mjs sample.wasm
import assert from 'node:assert/strict';
import fs from 'node:fs';
import { test } from 'node:test';
import { ExitStatus, MemFs, compile, load } from '../../web/bhop.mjs';
import { cFormat, parseFloatC } from '../../web/numeric.mjs';

const module = await compile(fs.readFileSync(process.argv[2]));
const start = async (options = {}) => {
  const out = [];
  const program = await load(module, { stdout: (s) => out.push(s), stderr: (s) => out.push(s), imports: { twice: (x) => 2 * x }, ...options });
  return Object.assign(program, { out: () => out.join('') });
};

test('exports convert C types', async () => {
  const { exports: e } = await start();
  assert.equal(e.add(2, -5), -3);
  assert.equal(e.wide(1n, 2n ** 63n), BigInt.asIntN(64, 2n ** 63n + 1n));
  assert.equal(e.half(0.5), 0.25);
  assert.equal(e.narrow(-1), 255);
  assert.equal(e.negative(5), -5);
  assert.equal(e.is_even(4), 1);
  assert.equal(e.ask_js(20), 41);
});

test('strtol and qsort', async () => {
  const p = await start();
  const end = p.allocate(new Uint8Array(8));
  const parse = (text, base = 10) => {
    const s = p.allocate(text);
    const v = p.exports.parse(s, base, end);
    return [v, Number(new DataView(p.memory.buffer).getBigUint64(Number(end), true) - s)];
  };
  assert.deepEqual(parse('  -123xyz'), [-123n, 6]);
  assert.deepEqual(parse('0x1fg', 0), [31n, 4]);
  assert.deepEqual(parse('0xg', 16), [0n, 1]);
  assert.deepEqual(parse('0755', 0), [493n, 4]);
  assert.deepEqual(parse('+z', 36), [35n, 2]);
  assert.deepEqual(parse('  -'), [0n, 0]);
  assert.deepEqual(parse('9223372036854775807'), [2n ** 63n - 1n, 19]);
  assert.deepEqual(parse('9223372036854775808'), [2n ** 63n - 1n, 19]);
  assert.deepEqual(parse('-9223372036854775808'), [-(2n ** 63n), 20]);
  assert.deepEqual(parse('-9223372036854775809'), [-(2n ** 63n), 20]);
  for (const n of [0, 1, 2, 3, 10, 1000]) {
    const values = BigInt64Array.from({ length: n }, (_, i) => BigInt((i * 7919) % 101 - 50));
    const at = p.allocate(new Uint8Array(values.buffer));
    p.exports.sort(at, BigInt(n));
    assert.deepEqual(new BigInt64Array(p.memory.buffer.slice(Number(at), Number(at) + 8 * n)), values.sort());
  }
});

test('text crosses over', async () => {
  const p = await start();
  const name = p.allocate('jänis 🐇');
  p.exports.greet(name);
  p.exports.free(name);
  assert.equal(p.out(), 'hello jänis 🐇\n');
});

test('a panic reports its place and throws', async () => {
  const p = await start();
  assert.throws(() => p.exports.add(2 ** 31 - 1, 1), (e) => e instanceof ExitStatus && e.status === 101);
  assert.match(p.out(), /panic\[integer-overflow\].*\n  at .*sample\.bhop:\d+:/);
});

test('tasks sleep side by side', async () => {
  const p = await start();
  const t = performance.now();
  assert.equal(await p.call('nap', 100n), 3);
  const took = performance.now() - t;
  assert.ok(took >= 99 && took < 190, `${took} ms`);
  assert.equal(await p.call('nap', 1n), 3);
});

test('two calls can overlap', async () => {
  const p = await start();
  assert.deepEqual(await Promise.all([p.call('nap', 30n), p.call('nap', 10n)]), [3, 3]);
  assert.equal(p.exports.add(1, 1), 2);
});

test('the page can call exports while tasks sleep', async () => {
  const p = await start();
  const nap = p.call('nap', 40n);
  const context = () => [p.exports.__stack_pointer.value, p.exports.__stack_limit.value];
  const before = context();
  for (let i = 0; i < 5; i++) {
    await new Promise((r) => setTimeout(r, 5));
    assert.deepEqual(context(), before);
    assert.equal(p.exports.recurse(20), p.exports.recurse(20));
  }
  assert.equal(await nap, 3);
  assert.deepEqual(context(), before);
});

test('without stack switching tasks run to completion one by one', async () => {
  const p = await start({ stackSwitching: false });
  assert.equal(p.exports.nap(5n), 3);
});

test('a stack overflow panics', async () => {
  const p = await start();
  assert.throws(() => p.exports.recurse(1_000_000), (e) => (e instanceof ExitStatus && e.status === 101) || e instanceof RangeError);
  const q = await start();
  await assert.rejects(q.call('big_task'), (e) => e instanceof ExitStatus && e.status === 101);
  assert.match(q.out(), /panic\[stack-overflow\]/);
});

test('main reads input and uses files', async () => {
  const p = await start({ stdin: 'one\ntwo\n' });
  assert.equal(await p.run(), 0);
  assert.equal(p.out(), '[one]\n[two]\n2 lines\ncarrot\nb\nopen a/b/c.txt: no such file or directory\n');
  assert.equal(new TextDecoder().decode(p.fs.readFile('/home/z/b/c.txt')), 'carrot');
});

test('main gives its stack back after waiting', async () => {
  let end;
  const p = await start({ stdin: () => new Promise((r) => { end = () => r(null); }) });
  const context = () => [p.exports.__stack_pointer.value, p.exports.__stack_limit.value];
  const before = context();
  const main = p.run();
  await new Promise((r) => setTimeout(r, 1));
  assert.equal(await p.call('nap', 1n), 3);
  end();
  assert.equal(await main, 0);
  assert.deepEqual(context(), before);
});

test('input may arrive later, in pieces', async () => {
  const pieces = ['one\ntwo\nthree\nfour\nfi', 've\n', null];
  const p = await start({ stdin: () => new Promise((r) => setTimeout(r, 5, pieces.shift())) });
  assert.equal(await p.run(), 0);
  assert.match(p.out(), /^\[one\]\n\[two\]\n\[three\]\n\[four\]\n\[five\]\n5 lines\n/);
});

test('file system', () => {
  const f = new MemFs({ '/d/x': 'text' });
  const code = (c, g) => assert.throws(g, { code: c });
  code('ENOENT', () => f.stat('/nope'));
  code('ENOTEMPTY', () => f.rmdir('/d'));
  code('EEXIST', () => f.mkdir('/d'));
  code('EINVAL', () => f.rename('/d', '/d/e'));
  code('ENOTDIR', () => f.stat('/d/x/y'));
  f.symlink('x', '/d/link');
  assert.equal(f.realpath('/d/link'), '/d/x');
  assert.equal(f.realpath('/d/../d/./x'), '/d/x');
  const h = f.open('/d', 0, 0);
  f.rename('/d', '/e');
  assert.equal(h.path, '/e');
  f.symlink('/loop', '/loop');
  code('ELOOP', () => f.stat('/loop'));
});

test('printf rounds exactly', () => {
  const bits = (x) => { const v = new DataView(new ArrayBuffer(8)); v.setFloat64(0, x); return v.getBigUint64(0); };
  const f = (format, ...args) => cFormat(format, () => { const a = args.shift(); return typeof a === 'bigint' ? a : bits(a); }, () => 'text');
  assert.equal(f('%.0f %.0f %.1f', 0.5, 1.5, 0.25), '0 2 0.2');
  assert.equal(f('%.20f', 0.1), '0.10000000000000000555');
  assert.equal(f('%.3e %.0e', 9.9996, 2.5), '1.000e+01 2e+00');
  assert.equal(f('%g %g %g %g', 1e-5, 100000, 1e6, 0), '1e-05 100000 1e+06 0');
  assert.equal(f('%+08.2f|%-8.1f|%8s', -1.005, 2, 0n), '-0001.00|2.0     |    text');
  assert.equal(f('%d %u %x %05d', -1n, -1n, 255n, -42n), '-1 4294967295 ff -0042');
  assert.equal(f('%.1f', 1.7976931348623157e308).length, 311);
});

test('strtod rounds once', () => {
  assert.deepEqual(parseFloatC(' -1.5e2x'), [-150, 7]);
  assert.deepEqual(parseFloatC('inf'), [Infinity, 3]);
  assert.deepEqual(parseFloatC('.'), [0, 0]);
  assert.equal(parseFloatC('1e'  )[1], 1);
  // Just above halfway between two floats; rounding to a double first loses that.
  assert.equal(parseFloatC('1.00000005960464477540', { single: true })[0], 1 + 2 ** -23);
  assert.equal(parseFloatC('1.000000059604644775390625', { single: true })[0], 1);
  assert.ok(parseFloatC('0.1', { mode: 'down' })[0] < parseFloatC('0.1', { mode: 'up' })[0]);
  assert.equal(parseFloatC('0.5', { mode: 'up' })[0], 0.5);
});
