// An in-memory file system with the operations the host needs.

export class FsError extends Error {
  constructor(code, errno) { super(code); this.code = code; this.errno = errno; }
}
const fail = (code) => { throw new FsError(code, ERRNO[code]); };
export const ERRNO = {
  EPERM: 1, ENOENT: 2, EIO: 5, EBADF: 9, ENOMEM: 12, EACCES: 13, EBUSY: 16, EEXIST: 17, EXDEV: 18, ENOTDIR: 20, EISDIR: 21, EINVAL: 22,
  ESPIPE: 29, ERANGE: 34, ENAMETOOLONG: 36, ENOSYS: 38, ENOTEMPTY: 39, ELOOP: 40,
};
export const O = { WRONLY: 1, RDWR: 2, CREAT: 0x40, EXCL: 0x80, TRUNC: 0x200, APPEND: 0x400, DIRECTORY: 0x10000, NOFOLLOW: 0x20000 };
const S_IFDIR = 0o040000, S_IFREG = 0o100000, S_IFLNK = 0o120000;

const encoder = new TextEncoder();
/** What the usual umask of 022 leaves of a mode. */
const UMASKED = 0o755;
let nextInode = 1;

class Node {
  constructor(kind, mode) {
    this.kind = kind; this.mode = mode; this.mtimeNs = BigInt(Date.now()) * 1000000n; this.ino = nextInode++;
    if (kind === 'dir') this.entries = new Map();
    if (kind === 'file') { this.data = new Uint8Array(0); this.size = 0; }
  }
  /** Enter `child` as `name`, and remember where it is. */
  put(name, child) { this.entries.set(name, child); child.parent = this; child.name = name; this.touch(); }
  take(name) { this.entries.get(name).parent = undefined; this.entries.delete(name); this.touch(); }
  get path() { return this.parent ? this.parent.path.replace(/\/$/, '') + '/' + this.name : this.name === undefined ? '/' : '/(deleted)'; }
  touch() { this.mtimeNs = BigInt(Date.now()) * 1000000n; }
  stat() {
    const type = this.kind === 'dir' ? S_IFDIR : this.kind === 'file' ? S_IFREG : S_IFLNK;
    return { mode: type | this.mode, size: this.kind === 'link' ? this.target.length : this.size ?? 0, mtimeNs: this.mtimeNs, ino: this.ino };
  }
  resize(n) {
    if (n > this.data.length) {
      const bigger = new Uint8Array(Math.max(n, this.data.length * 2, 256));
      bigger.set(this.data.subarray(0, this.size));
      this.data = bigger;
    } else if (n < this.size) this.data.fill(0, n, this.size);
    this.size = n;
    this.touch();
  }
}

class Handle {
  constructor(node) { this.node = node; }
  get path() { return this.node.path; }
  read(into, pos) {
    if (this.node.kind === 'dir') fail('EISDIR');
    const n = Math.max(0, Math.min(into.length, this.node.size - pos));
    into.set(this.node.data.subarray(pos, pos + n));
    return n;
  }
  write(from, pos) {
    const at = pos ?? this.node.size;
    if (at + from.length > this.node.size) this.node.resize(at + from.length);
    this.node.data.set(from, at);
    this.node.touch();
    return from.length;
  }
  truncate(n) { if (!(n >= 0)) fail('EINVAL'); this.node.resize(n); }
  stat() { return this.node.stat(); }
  close() {}
}

export class MemFs {
  constructor(files = {}) {
    this.root = new Node('dir', 0o755);
    for (const dir of ['tmp', 'home']) this.root.put(dir, new Node('dir', 0o777));
    for (const [path, data] of Object.entries(files)) this.writeFile(path, data);
  }

  /** [parent node, last name, node or undefined]; paths are absolute. */
  #walk(path, follow = true, depth = 0) {
    if (depth > 40) fail('ELOOP');
    const parts = path.split('/').filter((p) => p !== '' && p !== '.');
    const trail = [this.root];
    if (parts.length === 0) return { parent: this.root, name: '', node: this.root, trail: '/' };
    const names = [];
    for (let i = 0; i < parts.length; i++) {
      const dir = trail[trail.length - 1];
      if (dir.kind !== 'dir') fail('ENOTDIR');
      const last = i === parts.length - 1;
      if (parts[i] === '..') {
        if (trail.length > 1) { trail.pop(); names.pop(); }
        if (last) return { parent: dir, name: '..', node: trail[trail.length - 1], trail: '/' + names.join('/') };
        continue;
      }
      if (encoder.encode(parts[i]).length > 255) fail('ENAMETOOLONG');
      const node = dir.entries.get(parts[i]);
      if (node?.kind === 'link' && (follow || !last || path.endsWith('/'))) {
        const target = node.target.startsWith('/') ? node.target : '/' + [...names, node.target].join('/');
        return this.#walk([target, ...parts.slice(i + 1)].join('/') + (path.endsWith('/') ? '/' : ''), follow, depth + 1);
      }
      if (last) {
        if (node && path.endsWith('/') && node.kind !== 'dir') fail('ENOTDIR');
        return { parent: dir, name: parts[i], node, trail: '/' + [...names, parts[i]].join('/') };
      }
      if (!node) fail('ENOENT');
      trail.push(node);
      names.push(parts[i]);
    }
  }
  #need(path, follow) {
    const r = this.#walk(path, follow);
    if (!r.node) fail('ENOENT');
    return r;
  }

  open(path, flags, mode) {
    let { parent, name, node } = this.#walk(path, !(flags & O.NOFOLLOW));
    if (node && (flags & O.CREAT) && (flags & O.EXCL)) fail('EEXIST');
    if (node?.kind === 'link') fail('ELOOP');
    if (!node) {
      if (!(flags & O.CREAT)) fail('ENOENT');
      if (path.endsWith('/')) fail('EISDIR');
      node = new Node('file', mode & UMASKED);
      parent.put(name, node);
    }
    if ((flags & O.DIRECTORY) && node.kind !== 'dir') fail('ENOTDIR');
    if ((flags & 3) !== 0 && node.kind === 'dir') fail('EISDIR');
    if ((flags & O.TRUNC) && node.kind === 'file') node.resize(0);
    return new Handle(node);
  }
  stat(path, follow = true) { return this.#need(path, follow).node.stat(); }
  mkdir(path, mode = 0o755) {
    const { parent, name, node } = this.#walk(path.replace(/\/+$/, '') || '/', false);
    if (node) fail('EEXIST');
    parent.put(name, new Node('dir', mode & UMASKED));
  }
  unlink(path) {
    const { parent, name, node } = this.#need(path, false);
    if (node.kind === 'dir') fail('EISDIR');
    parent.take(name);
  }
  rmdir(path) {
    const { parent, name, node } = this.#need(path, false);
    if (node.kind !== 'dir') fail('ENOTDIR');
    if (node === this.root || name === '..') fail('EINVAL');
    if (node.entries.size > 0) fail('ENOTEMPTY');
    parent.take(name);
  }
  rename(from, to) {
    const a = this.#need(from, false);
    const b = this.#walk(to, false);
    // Directories that have no name of their own to move or to replace.
    for (const { node, name } of [a, b]) if (node === this.root || name === '..') fail('EBUSY');
    if (b.node === a.node) return;
    if (a.node.kind === 'dir') {
      if ((b.trail + '/').startsWith(a.trail + '/')) fail('EINVAL');
      if (b.node && b.node.kind !== 'dir') fail('ENOTDIR');
      if (b.node && b.node.entries.size > 0) fail('ENOTEMPTY');
    } else if (b.node?.kind === 'dir') fail('EISDIR');
    if (b.node) b.parent.take(b.name);
    a.parent.take(a.name);
    b.parent.put(b.name, a.node);
  }
  symlink(target, path) {
    const { parent, name, node } = this.#walk(path, false);
    if (node) fail('EEXIST');
    const link = new Node('link', 0o777);
    link.target = target;
    parent.put(name, link);
  }
  readlink(path) {
    const { node } = this.#need(path, false);
    if (node.kind !== 'link') fail('EINVAL');
    return node.target;
  }
  realpath(path) { return this.#need(path, true).trail; }
  readdir(path) {
    const { node } = this.#need(path, true);
    if (node.kind !== 'dir') fail('ENOTDIR');
    return [...node.entries].map(([name, n]) => ({ name, kind: n.kind, ino: n.ino }));
  }

  // Conveniences for the embedding page.
  writeFile(path, data) {
    const parts = path.split('/').filter(Boolean);
    for (let i = 1; i < parts.length; i++) {
      const dir = '/' + parts.slice(0, i).join('/');
      if (!this.#walk(dir).node) this.mkdir(dir);
    }
    const h = this.open(path, O.CREAT | O.TRUNC | O.WRONLY, 0o644);
    h.write(typeof data === 'string' ? encoder.encode(data) : data, 0);
  }
  readFile(path) {
    const { node } = this.#need(path, true);
    if (node.kind !== 'file') fail('EISDIR');
    return node.data.slice(0, node.size);
  }
  exists(path) { try { this.stat(path); return true; } catch { return false; } }
}
