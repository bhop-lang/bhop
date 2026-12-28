// Runs wasm64 modules built by `bhopc build --target=wasm64-web`.
//
//   import { load } from './bhop.mjs';
//   const program = await load(fetch('app.wasm'), { stdout: (text) => ... });
//   const status = await program.run();      // `main`, resolves to the exit status
//   program.exports.add(1, 2);               // any `@export` function
//
// C integers of up to 32 bits are numbers, 64-bit integers and pointers are
// BigInts, floats are numbers.

import { cFormat, parseFloatC } from './numeric.mjs';
import { MemFs, ERRNO, O } from './memfs.mjs';

export { MemFs } from './memfs.mjs';

const NEVER = 0x7fffffffffffffffn;

export class ExitStatus extends Error {
  constructor(status) { super(`program exited with status ${status}`); this.status = status; }
}
export class Deadlock extends Error {
  constructor() { super('deadlock: every task is waiting for another one'); }
}

/** True if this engine can run the modules at all. */
export function supported() {
  // (module (memory i64 1))
  return typeof WebAssembly === 'object' &&
    WebAssembly.validate(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 5, 3, 1, 4, 1]));
}
/** True if blocked tasks can give way to others (JavaScript Promise Integration). */
export function hasStackSwitching() { return typeof WebAssembly?.Suspending === 'function'; }

export async function compile(source) {
  const input = await source;
  if (input instanceof WebAssembly.Module) return input;
  if (typeof Response !== 'undefined' && input instanceof Response) {
    if (!input.ok) throw new Error(`${input.url}: HTTP ${input.status}`);
    return WebAssembly.compile(await input.arrayBuffer());
  }
  return WebAssembly.compile(input);
}

export async function load(source, options = {}) {
  const module = await compile(source);
  return new Program(module, options).start();
}

const lineWriter = (sink) => {
  const decoder = new TextDecoder();
  return (bytes) => { const text = decoder.decode(bytes, { stream: true }); if (text) sink(text, bytes); };
};

export class Program {
  #module; #options; #decoder = new TextDecoder(); #encoder = new TextEncoder();
  #parked = new Map(); #live = 0; #io = 0; #aborts = new Set(); #page; #yields = 0; #epoch = 0; #asking; #pending;
  #fds = []; #dirs = new Map(); #env = new Map(); #roundingMode = 0; #stdin; #shaders;

  constructor(module, options) {
    this.#module = module;
    this.#options = options;
    this.fs = options.fs ?? new MemFs();
    this.cwd = options.cwd ?? '/home';
    this.jspi = options.stackSwitching ?? hasStackSwitching();
  }

  async start() {
    const text = this.#options.stdout ?? ((s) => console.log(s.replace(/\n$/, '')));
    const err = this.#options.stderr ?? ((s) => console.error(s.replace(/\n$/, '')));
    this.#fds[0] = { stream: 'in' };
    this.#fds[1] = { stream: 'out', sink: this.#options.stdoutBytes ?? lineWriter(text) };
    this.#fds[2] = { stream: 'out', sink: this.#options.stderrBytes ?? lineWriter(err) };
    this.#stdin = this.#options.stdin ?? '';
    const own = this.#imports();
    const { imports = {} } = this.#options;
    const user = typeof imports === 'function' ? imports(this) : imports;
    const env = {};
    for (const { module, name, kind } of WebAssembly.Module.imports(this.#module)) {
      if (module !== 'env' || kind !== 'function') throw new Error(`unexpected import ${module}.${name}`);
      const f = user[name] ?? own[name] ?? MATH[name];
      env[name] = f ?? (() => { throw new Error(`the program called '${name}', which this host does not provide`); });
    }
    if (this.jspi) {
      for (const name of ['bhop_host_park', 'bhop_host_read', 'bhop_host_await']) {
        if (env[name]) env[name] = new WebAssembly.Suspending(env[name]);
      }
    }
    const instance = await WebAssembly.instantiate(this.#module, { env });
    this.exports = instance.exports;
    this.memory = instance.exports.memory;
    this.#page = this.#context();
    return this;
  }

  // ---- For the embedding page ----

  /** Run `main`. Resolves to the exit status. */
  async run() {
    if (!this.exports.main) throw new Error('the module has no main function');
    const argv = this.#pointers([this.#options.program ?? 'program', ...(this.#options.args ?? [])]);
    const envp = this.#pointers(Object.entries(this.#options.env ?? {}).map(([k, v]) => `${k}=${v}`));
    const argc = 1 + (this.#options.args?.length ?? 0);
    try { return await this.#thread('main', [argc, argv, envp]); }
    catch (e) {
      if (e instanceof ExitStatus) return e.status;
      // A RangeError in most engines, an InternalError in Firefox.
      if (!/call stack size exceeded|too much recursion/i.test(e?.message)) throw e;
      this.#fds[2].sink(this.#encoder.encode('panic[stack-overflow]: the calls are nested too deeply for this JavaScript engine\n'));
      return 101;
    }
  }

  /** Call an export that may block (sleep, join a task, wait on a channel). */
  async call(name, ...args) {
    const { malloc, free, bhop_wasm_thread_switch: change } = this.exports;
    const stack = malloc(1048576n);
    const page = change(0n);
    const thread = change(page);
    if (stack === 0n || thread === page) { free(stack); if (thread !== page) free(thread); throw new Error('out of memory'); }
    try { return await this.#thread(name, args, { thread, top: (stack + 1048576n) & ~15n, limit: stack + 65536n }); }
    finally { free(stack); free(thread); }
  }

  /** A view of `length` bytes of memory. Growth invalidates it, so do not keep it. */
  bytes(pointer, length) { return new Uint8Array(this.memory.buffer, Number(pointer), Number(length)); }
  /** Decode `length` bytes of UTF-8. */
  text(pointer, length) { return this.#decoder.decode(this.bytes(pointer, length)); }
  /** Decode a NUL-terminated string. */
  cstring(pointer) {
    const all = new Uint8Array(this.memory.buffer), at = Number(pointer);
    return this.#decoder.decode(all.subarray(at, all.indexOf(0, at)));
  }
  /** Copy text or bytes into new NUL-terminated memory. Release with `exports.free`. */
  allocate(data) {
    const bytes = typeof data === 'string' ? this.#encoder.encode(data) : data;
    const p = this.exports.malloc(BigInt(bytes.length + 1));
    if (p === 0n) throw new Error('out of memory');
    const view = this.bytes(p, bytes.length + 1);
    view.set(bytes);
    view[bytes.length] = 0;
    return p;
  }

  // ---- Threads ----

  #pointers(strings) {
    const p = this.exports.malloc(BigInt((strings.length + 1) * 8));
    if (p === 0n) throw new Error('out of memory');
    const values = [...strings.map((s) => this.allocate(s)), 0n];
    const view = this.#view();
    values.forEach((v, i) => view.setBigUint64(Number(p) + i * 8, v, true));
    return p;
  }

  /** Start `name`. Without `own`, it runs as the page itself, on the main stack. */
  #thread(name, args, own) {
    const enter = this.jspi ? WebAssembly.promising(this.exports[name]) : this.exports[name];
    return new Promise((resolve, reject) => {
      this.#aborts.add(reject);
      this.#live++;
      const epoch = this.#epoch;
      const base = own ? null : this.#context();
      const done = () => {
        // The last thing to run may have been this call, on its own stack.
        if (base) this.#page = base;
        this.#become(this.#page);
        if (epoch !== this.#epoch) return;
        this.#live--; this.#aborts.delete(reject); this.#checkDeadlock();
      };
      const fail = (e) => { done(); reject(e); };
      try {
        const r = this.#enter(() => enter(...args), own);
        if (this.jspi) r.then((v) => { done(); resolve(v); }, fail);
        else { done(); resolve(r); }
      } catch (e) { fail(e); }
    });
  }

  /**
   * Run `f` in the context `own`, until it ends or suspends. JavaScript that
   * runs meanwhile calls exports as the page: with the page's thread and stack.
   */
  #enter(f, own) {
    if (!own) return f();
    const page = this.#context();
    this.#become(own);
    try { return f(); } finally { this.#become(page); }
  }
  #context() {
    const { __stack_pointer: top, __stack_limit: limit, bhop_wasm_thread_switch: change } = this.exports;
    const thread = change(1n);
    change(thread);
    return { thread, top: top.value, limit: limit.value };
  }
  #become({ thread, top, limit }) {
    this.exports.bhop_wasm_thread_switch(thread);
    this.exports.__stack_pointer.value = top;
    this.exports.__stack_limit.value = limit;
  }

  /** End every call and task. Those that wait are never resumed. */
  #abortAll(e) {
    this.#epoch++;
    this.#live = this.#io = 0;
    for (const { timer } of this.#parked.values()) clearTimeout(timer);
    this.#parked.clear();
    const aborts = [...this.#aborts];
    this.#aborts.clear();
    for (const reject of aborts) reject(e);
  }
  /** `f`, unless everything has been ended by the time it is called. */
  #ifAlive(f) { const epoch = this.#epoch; return (...args) => { if (epoch === this.#epoch) return f(...args); }; }

  #checkDeadlock() {
    if (!this.jspi || this.#io > 0 || this.#live === 0 || this.#parked.size < this.#live) return;
    for (const p of this.#parked.values()) if (p.timed) return;
    this.#abortAll(new Deadlock());
  }

  #spawn(thread, top, limit) {
    const own = { thread, top, limit };
    if (!this.jspi) {
      this.#enter(() => this.exports.bhop_wasm_thread_main(thread), own);
      return 0;
    }
    this.#live++;
    const enter = WebAssembly.promising(this.exports.bhop_wasm_thread_main);
    queueMicrotask(this.#ifAlive(() => {
      const ended = this.#ifAlive(() => { this.#live--; this.#checkDeadlock(); });
      const failed = this.#ifAlive((e) => this.#abortAll(e));
      this.#enter(() => enter(thread), own).then(() => { this.#become(this.#page); ended(); }, (e) => { this.#become(this.#page); failed(e); });
    }));
    return 0;
  }

  /**
   * About to suspend. What runs next in JavaScript must not find the stack or
   * thread of the suspended task; the task restores its own when it resumes.
   */
  #suspend(thread) {
    if (thread === this.#page.thread) this.#page = this.#context(); // `main` keeps its frames
    else this.#become(this.#page);
  }

  #park(th, until) {
    const now = nowNs();
    if (!this.jspi) {
      if (until === NEVER) throw new Error('this browser cannot switch between tasks (no JavaScript Promise Integration), and the running one is waiting for another');
      while (nowNs() < until);
      return 1;
    }
    this.#suspend(th);
    if (until <= now) {
      // Yield. Now and then let timers and events through as well.
      return new Promise((r) => (++this.#yields % 64 ? queueMicrotask : macrotask)(this.#ifAlive(() => r(1))));
    }
    return new Promise((resolve) => {
      const entry = { resolve, timed: until !== NEVER, timer: undefined };
      const arm = () => {
        const left = Number(until - nowNs()) / 1e6;
        if (left <= 0) { this.#parked.delete(th); resolve(1); }
        else entry.timer = setTimeout(arm, Math.min(left, 0x7fffffff));
      };
      this.#parked.set(th, entry);
      if (entry.timed) arm(); else this.#checkDeadlock();
    });
  }

  #wake(th) {
    const entry = this.#parked.get(th);
    if (!entry) return;
    this.#parked.delete(th);
    clearTimeout(entry.timer);
    entry.resolve(0);
  }

  /** Suspend the running task until `promise` ends. Its result is what `finish` or `fail` makes of it. */
  #later(promise, finish, fail) {
    this.#io++;
    this.#suspend(this.#context().thread);
    return new Promise((resolve) => {
      const end = (f) => this.#ifAlive((v) => { this.#io--; resolve(f(v)); });
      promise.then(end(finish), end(fail));
    });
  }

  // ---- libc ----

  #view() { return new DataView(this.memory.buffer); }
  #setErrno(n) { this.#view().setInt32(Number(this.exports.__errno_location()), n, true); }

  /** Run a file operation; on failure set errno and return -1. */
  #io32(f) {
    try { return f() ?? 0; }
    catch (e) {
      const errno = typeof e.errno === 'number' ? Math.abs(e.errno) : undefined;
      if (errno === undefined) throw e;
      this.#setErrno(errno);
      return -1;
    }
  }
  #io64(f) { return BigInt(this.#io32(f)); }
  #error(code) { const e = new Error(code); e.errno = ERRNO[code]; throw e; }
  #file(fd) { const f = this.#fds[fd]; if (!f) this.#error('EBADF'); return f; }

  #path(dirfd, pointer) {
    const p = this.cstring(pointer);
    if (p === '') this.#error('ENOENT');
    const self = /^\/proc\/self\/fd\/(\d+)$/.exec(p);
    if (self) return this.#file(Number(self[1])).handle?.path ?? p;
    if (p.startsWith('/')) return p;
    const base = dirfd === -100 ? this.cwd : this.#file(dirfd).handle.path;
    return base.replace(/\/$/, '') + '/' + p;
  }

  /** The text of a shader that the compiler put into the module, or a null pointer. */
  #shader(wanted) {
    if (!this.#shaders) {
      this.#shaders = new Map();
      for (const section of WebAssembly.Module.customSections(this.#module, 'bhop.shaders')) {
        const bytes = new Uint8Array(section);
        let at = 0;
        const next = () => {
          let n = 0;
          for (let shift = 0; ; shift += 7) { const b = bytes[at++]; n += (b & 127) * 2 ** shift; if (b < 128) break; }
          at += n;
          return this.#decoder.decode(bytes.subarray(at - n, at));
        };
        while (at < bytes.length) { const name = next(); this.#shaders.set(name, next()); }
      }
    }
    const text = this.#shaders.get(wanted);
    if (typeof text === 'string') this.#shaders.set(wanted, this.allocate(text));
    return this.#shaders.get(wanted) ?? 0n;
  }

  #compare(a, b, max) {
    const all = new Uint8Array(this.memory.buffer), p = Number(a), q = Number(b);
    for (let i = 0; i < max; i++) {
      if (all[p + i] !== all[q + i]) return all[p + i] - all[q + i];
      if (all[p + i] === 0) break;
    }
    return 0;
  }

  #writeStat(at, s) {
    const v = this.#view(), p = Number(at);
    this.bytes(at, 144).fill(0);
    v.setBigUint64(p + 8, BigInt(s.ino ?? 0), true);
    v.setUint32(p + 24, s.mode, true);
    v.setBigInt64(p + 48, BigInt(s.size), true);
    const sec = s.mtimeNs / 1000000000n;
    v.setBigInt64(p + 88, sec, true);
    v.setBigInt64(p + 96, s.mtimeNs - sec * 1000000000n, true);
  }

  #readInto(fd, view) {
    const f = this.#file(fd);
    if (f.stream === 'out') this.#error('EBADF');
    if (f.stream === 'in') return this.#readStdin(view);
    const n = f.handle.read(view, f.pos);
    f.pos += n;
    return n;
  }

  /** Input is a string, bytes, or a function returning either (or null at the end), possibly later. */
  #readStdin(view) {
    const take = (data) => {
      if (data === null || data === undefined) return 0;
      const bytes = typeof data === 'string' ? this.#encoder.encode(data) : data;
      const n = Math.min(bytes.length, view.length);
      view.set(bytes.subarray(0, n));
      if (typeof this.#stdin !== 'function') this.#stdin = bytes.subarray(n);
      else this.#pending = n < bytes.length ? bytes.subarray(n) : undefined;
      return n;
    };
    if (typeof this.#stdin !== 'function') return take(this.#stdin);
    if (this.#pending) return take(this.#pending);
    // One question at a time, if several tasks read.
    if (this.#asking) return this.#asking.then(() => this.#readStdin(view));
    const got = this.#stdin(view.length);
    if (typeof got?.then !== 'function') return take(got);
    const read = got.then(take);
    const over = () => { this.#asking = undefined; };
    this.#asking = read.then(over, over);
    return read;
  }

  #writeFrom(fd, bytes) {
    const f = this.#file(fd);
    if (f.stream === 'out') { f.sink(bytes.slice()); return bytes.length; }
    if (!f.handle || !(f.flags & 3)) this.#error('EBADF');
    const append = f.flags & O.APPEND;
    const n = f.handle.write(bytes, append ? undefined : f.pos);
    f.pos = append ? Number(f.handle.stat().size) : f.pos + n;
    return n;
  }

  #imports() {
    const n = Number;
    const vectors = (fd, iov, count, f) => {
      let total = 0;
      for (let i = 0; i < count; i++) {
        const v = this.#view(), at = n(iov) + i * 16;
        const bytes = this.bytes(v.getBigUint64(at, true), v.getBigUint64(at + 8, true));
        const got = f(fd, bytes);
        total += got;
        if (got < bytes.length) break;
      }
      return total;
    };
    const exit = (status) => { const e = new ExitStatus(status & 0xff); this.#abortAll(e); throw e; };
    const unsupported32 = () => { this.#setErrno(ERRNO.ENOSYS); return -1; };
    const words = (p) => { let at = n(p); return () => { const w = this.#view().getBigInt64(at, true); at += 8; return w; }; };
    const parse = (single) => (s, end) => {
      const mode = single ? 'nearest' : this.#roundingMode === 0x400 ? 'down' : this.#roundingMode === 0x800 ? 'up' : 'nearest';
      const [value, used, range] = parseFloatC(this.cstring(s), { single, mode });
      if (range) this.#setErrno(ERRNO.ERANGE);
      if (end) this.#view().setBigUint64(n(end), s + BigInt(used), true);
      return value;
    };
    return {
      bhop_host_park: (th, until) => this.#park(th, until),
      bhop_host_wake: (th) => this.#wake(th),
      bhop_host_spawn: (th, top, limit) => this.#spawn(th, top, limit),
      bhop_host_read: (fd, p, len) => {
        const fail = (e) => this.#io64(() => { throw typeof e?.errno === 'number' ? e : Object.assign(new Error('EIO', { cause: e }), { errno: ERRNO.EIO }); });
        // Growing memory while suspended detaches views, so late input is staged.
        const late = this.#fds[fd]?.stream === 'in' && typeof this.#stdin === 'function';
        const view = late ? new Uint8Array(Math.min(n(len), 65536)) : this.bytes(p, len);
        const finish = (got) => { if (late) this.bytes(p, got).set(view.subarray(0, got)); return BigInt(got); };
        try {
          const r = this.#readInto(fd, view);
          if (typeof r?.then !== 'function') return finish(r);
          if (!this.jspi) { console.error('reading input that arrives later needs JavaScript Promise Integration'); this.#error('ENOSYS'); }
          const { thread } = this.#context();
          return this.#later(r, finish, (e) => {
            // `errno` belongs to the thread that reads.
            const page = this.exports.bhop_wasm_thread_switch(thread);
            try { return fail(e); } finally { this.exports.bhop_wasm_thread_switch(page); }
          });
        } catch (e) { return fail(e); }
      },
      bhop_host_await: (name, arg) => {
        const key = this.cstring(name), f = this.#options.waits?.[key];
        if (!f) throw new Error(`the program waits for '${key}', which this page does not provide`);
        const finish = (v) => BigInt(v ?? 0);
        const r = f(arg, this);
        if (typeof r?.then !== 'function') return finish(r);
        if (!this.jspi) throw new Error(`waiting for '${key}' needs JavaScript Promise Integration, which this browser lacks`);
        return this.#later(r, finish, (e) => { this.#abortAll(e); });
      },
      write: (fd, p, len) => this.#io64(() => this.#writeFrom(fd, this.bytes(p, len))),
      writev: (fd, iov, count) => this.#io64(() => vectors(fd, iov, count, (f, b) => this.#writeFrom(f, b))),
      close: (fd) => this.#io32(() => { this.#file(fd).handle?.close(); this.#fds[fd] = undefined; }),
      openat: (dir, path, flags, va) => this.#io32(() => {
        const mode = flags & O.CREAT ? n(words(va)() & 0o7777n) : 0;
        const handle = this.fs.open(this.#path(dir, path), flags, mode);
        let fd = 3;
        while (this.#fds[fd]) fd++;
        this.#fds[fd] = { handle, pos: 0, flags };
        return fd;
      }),
      fstat: (fd, out) => this.#io32(() => {
        const f = this.#file(fd);
        this.#writeStat(out, f.handle ? f.handle.stat() : { mode: 0o100600, size: 0, mtimeNs: 0n });
      }),
      fstatat: (dir, path, out, flags) => this.#io32(() => this.#writeStat(out, this.fs.stat(this.#path(dir, path), !(flags & 0x100)))),
      ftruncate: (fd, size) => this.#io32(() => { const f = this.#file(fd); if (!f.handle || !(f.flags & 3) || size < 0n) this.#error('EINVAL'); f.handle.truncate(n(size)); }),
      fsync: (fd) => this.#io32(() => { this.#file(fd); }),
      fcntl: (fd, cmd) => this.#io32(() => { const f = this.#file(fd); return cmd === 3 ? f.flags ?? 2 : 0; }),
      isatty: () => 0,
      getpid: () => 1, getuid: () => 1000,
      mkdir: (path, mode) => this.#io32(() => this.fs.mkdir(this.#path(-100, path), mode)),
      mkdirat: (dir, path, mode) => this.#io32(() => this.fs.mkdir(this.#path(dir, path), mode)),
      unlinkat: (dir, path, flags) => this.#io32(() => { const p = this.#path(dir, path); if (flags & 0x200) this.fs.rmdir(p); else this.fs.unlink(p); }),
      renameat: (d1, p1, d2, p2) => this.#io32(() => this.fs.rename(this.#path(d1, p1), this.#path(d2, p2))),
      realpath: (path, out) => {
        let real;
        if (this.#io32(() => { real = this.#encoder.encode(this.fs.realpath(this.#path(-100, path))); }) < 0) return 0n;
        const view = this.bytes(out, real.length + 1);
        view.set(real); view[real.length] = 0;
        return out;
      },
      readlinkat: (dir, path, out, size) => this.#io64(() => {
        const raw = this.cstring(path);
        const text = raw.startsWith('/proc/self/fd/') ? this.#path(dir, path) : this.fs.readlink(this.#path(dir, path));
        const bytes = this.#encoder.encode(text).subarray(0, n(size));
        this.bytes(out, bytes.length).set(bytes);
        return bytes.length;
      }),
      readlink: (path, out, size) => this.#imports().readlinkat(-100, path, out, size),
      fdopendir: (fd) => {
        let entries;
        if (this.#io32(() => { entries = this.fs.readdir(this.#file(fd).handle.path); }) < 0) return 0n;
        const d = this.exports.malloc(300n);
        if (d === 0n) return 0n;
        this.#dirs.set(d, { fd, at: 0, entries: [{ name: '.', kind: 'dir' }, { name: '..', kind: 'dir' }, ...entries] });
        return d;
      },
      dirfd: (d) => this.#dirs.get(d).fd,
      readdir: (d) => {
        const dir = this.#dirs.get(d);
        const e = dir.entries[dir.at++];
        if (!e) return 0n;
        const name = this.#encoder.encode(e.name);
        if (name.length > 255) { this.#setErrno(ERRNO.ENAMETOOLONG); return 0n; }
        const v = this.#view(), at = n(d);
        v.setBigUint64(at, BigInt(e.ino ?? 1), true);
        v.setUint16(at + 16, 280, true);
        v.setUint8(at + 18, e.kind === 'dir' ? 4 : e.kind === 'link' ? 10 : 8);
        this.bytes(at + 19, name.length + 1).set([...name, 0]);
        return d;
      },
      closedir: (d) => { const { fd } = this.#dirs.get(d); this.#fds[fd]?.handle?.close(); this.#fds[fd] = undefined; this.#dirs.delete(d); this.exports.free(d); return 0; },
      getcwd: (out, size) => {
        const bytes = this.#encoder.encode(this.cwd + '\0');
        if (bytes.length > n(size)) { this.#setErrno(34); return 0n; }
        this.bytes(out, bytes.length).set(bytes);
        return out;
      },
      mmap: (_a, len, _p, _f, fd, off) => {
        const p = this.exports.malloc(len);
        if (p === 0n) return -1n;
        const ok = this.#io32(() => { const view = this.bytes(p, len); view.fill(0); this.#file(fd).handle.read(view, n(off)); });
        if (ok < 0) { this.exports.free(p); return -1n; }
        return p;
      },
      munmap: (p) => { this.exports.free(p); return 0; },
      poll: (fds, count) => {
        const v = this.#view();
        for (let i = 0; i < count; i++) v.setInt16(n(fds) + i * 8 + 6, v.getInt16(n(fds) + i * 8 + 4, true) & 5, true);
        return count;
      },
      clock_gettime: (clock, out) => {
        const ns = clock === 0 ? BigInt(Date.now()) * 1000000n : nowNs();
        this.#view().setBigInt64(n(out), ns / 1000000000n, true);
        this.#view().setBigInt64(n(out) + 8, ns % 1000000000n, true);
        return 0;
      },
      getentropy: (p, len) => { crypto.getRandomValues(this.bytes(p, len)); return 0; },
      getenv: (name) => {
        const key = this.cstring(name);
        const value = this.#options.env?.[key];
        if (value === undefined) return 0n;
        if (!this.#env.has(key)) this.#env.set(key, this.allocate(String(value)));
        return this.#env.get(key);
      },
      bhop_gles_open: () => 3, // unavailable: kernels that compute run on the CPU
      bhop_gles_shader: (name, len) => this.#shader(this.text(name, len)),
      exit, _Exit: exit,
      abort: () => exit(134),
      raise: (sig) => exit(128 + sig),
      pause: () => exit(1),
      snprintf: (out, size, format, va) => {
        const text = this.#encoder.encode(cFormat(this.cstring(format), words(va), (p) => this.cstring(p)));
        if (size > 0n) {
          const kept = text.subarray(0, n(size) - 1);
          const view = this.bytes(out, kept.length + 1);
          view.set(kept); view[kept.length] = 0;
        }
        return text.length;
      },
      printf: (format, va) => {
        const bytes = this.#encoder.encode(cFormat(this.cstring(format), words(va), (p) => this.cstring(p)));
        return this.#io32(() => this.#writeFrom(1, bytes));
      },
      puts: (p) => this.#io32(() => this.#writeFrom(1, this.#encoder.encode(this.cstring(p) + '\n'))),
      putchar: (c) => this.#io32(() => { this.#writeFrom(1, Uint8Array.of(c)); return c & 0xff; }),
      strcmp: (a, b) => this.#compare(a, b, Infinity),
      strncmp: (a, b, max) => this.#compare(a, b, n(max)),
      strdup: (p) => {
        const all = new Uint8Array(this.memory.buffer);
        const text = all.slice(n(p), all.indexOf(0, n(p)));
        const copy = this.exports.malloc(BigInt(text.length + 1));
        if (copy !== 0n) this.bytes(copy, text.length + 1).set([...text, 0]);
        return copy;
      },
      strtod: parse(false),
      strtof: parse(true),
      fegetround: () => this.#roundingMode,
      fesetround: (mode) => { this.#roundingMode = mode; return 0; },
      __xpg_strerror_r: (err, out, size) => {
        const text = this.#encoder.encode((MESSAGES[err] ?? `Unknown error ${err}`) + '\0');
        if (size === 0n) return ERRNO.ERANGE;
        const kept = text.subarray(0, n(size));
        kept[kept.length - 1] = 0;
        this.bytes(out, kept.length).set(kept);
        return kept.length < text.length ? ERRNO.ERANGE : 0;
      },
      fflush: () => 0,
      fopen: () => 0n, fclose: () => 0, fwrite: () => 0n,
      syscall: () => { this.#setErrno(ERRNO.ENOSYS); return -1n; },
      kill: unsupported32, waitpid: unsupported32, waitid: unsupported32, pipe: unsupported32, pipe2: unsupported32,
      epoll_create1: unsupported32, epoll_ctl: unsupported32, epoll_wait: unsupported32,
      posix_spawn_file_actions_init: () => 0, posix_spawn_file_actions_destroy: () => 0,
      posix_spawn_file_actions_addopen: () => 0, posix_spawn_file_actions_adddup2: () => 0,
      posix_spawn_file_actions_addchdir_np: () => 0,
      posix_spawnattr_init: () => 0, posix_spawnattr_destroy: () => 0, posix_spawnattr_setflags: () => 0,
      posix_spawnattr_setsigmask: () => 0, posix_spawnattr_setsigdefault: () => 0,
      posix_spawnp: () => ERRNO.ENOSYS,
    };
  }
}

/** x * 2^n, rounded once: the steps down keep 53 bits clear of the subnormals. */
const ldexp = (x, n) => {
  let y = x, e = n;
  for (let i = 0; i < 2 && e > 1023; i++) { y *= 2 ** 1023; e -= 1023; }
  for (let i = 0; i < 2 && e < -1022; i++) { y *= 2 ** -969; e += 969; }
  return y * 2 ** Math.max(-1022, Math.min(1023, e));
};
const MATH = { abs: Math.abs, labs: (x) => (x < 0n ? -x : x), llabs: (x) => (x < 0n ? -x : x), ldexp, fmod: (a, b) => a % b, fmodf: (a, b) => a % b, exp2: (x) => 2 ** x, expf: Math.exp };
for (const f of ['sin', 'cos', 'tan', 'asin', 'acos', 'atan', 'sinh', 'cosh', 'tanh', 'exp', 'log', 'log2', 'log10', 'atan2', 'pow', 'hypot']) MATH[f] ??= Math[f];
// C: pow(1, NaN) = pow(-1, ±inf) = 1.
MATH.pow = (x, y) => (x === 1 || (x === -1 && Math.abs(y) === Infinity) ? 1 : x ** y);

const nowNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1000)) * 1000n;

const macrotask = typeof setImmediate === 'function' ? setImmediate : (() => {
  const { port1, port2 } = new MessageChannel(), queue = [];
  port1.onmessage = () => queue.shift()?.();
  return (f) => { queue.push(f); port2.postMessage(0); };
})();

const MESSAGES = {
  1: 'Operation not permitted', 2: 'No such file or directory', 4: 'Interrupted system call', 5: 'Input/output error', 9: 'Bad file descriptor',
  11: 'Resource temporarily unavailable', 12: 'Cannot allocate memory', 13: 'Permission denied', 17: 'File exists',
  18: 'Invalid cross-device link', 20: 'Not a directory', 21: 'Is a directory', 22: 'Invalid argument', 28: 'No space left on device',
  29: 'Illegal seek', 32: 'Broken pipe', 34: 'Numerical result out of range', 36: 'File name too long', 38: 'Function not implemented',
  39: 'Directory not empty', 40: 'Too many levels of symbolic links', 75: 'Value too large for defined data type', 110: 'Connection timed out', 125: 'Operation canceled',
};
