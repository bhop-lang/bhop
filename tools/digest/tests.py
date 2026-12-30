"""Write tests/conformance/std/digest-*.bhop, with expected output from reference.py."""
import hashlib, os
from reference import ALGS, sponge

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
out = os.path.join(ROOT, 'tests', 'conformance', 'std')
NAMES = list(ALGS)
ENUM = {'md5': 'Md5', 'sha1': 'Sha1', 'sha224': 'Sha224', 'sha256': 'Sha256', 'sha384': 'Sha384',
        'sha512': 'Sha512', 'sha512_224': 'Sha512_224', 'sha512_256': 'Sha512_256',
        'sha3_224': 'Sha3_224', 'sha3_256': 'Sha3_256', 'sha3_384': 'Sha3_384', 'sha3_512': 'Sha3_512',
        'keccak224': 'Keccak224', 'keccak256': 'Keccak256', 'keccak384': 'Keccak384', 'keccak512': 'Keccak512'}
def shake(bits, m, n): return sponge(m, 168 if bits == 128 else 136, 0x1f, n)
def msg(n): return bytes((i * 31 + 7) & 255 for i in range(n))
HELPERS = '''
fn message(n: usize) List[u8] {
    var m = List[u8].with_capacity(n);
    for (i in 0..n) { m.push(((i * 31 + 7) & 255) as u8); }
    return move m;
}

fn show(name: str, d: []u8) {
    io.print("{} {}\\n", name, digest.hex(d));
}
'''
def header(spec_note, lines):
    return ('// Spec: std.md 9.5 Message digests\n// Milestone: 10\n' + spec_note +
            '// expect-stdout:\n' + ''.join(f'//   {l}\n' for l in lines) +
            '\nimport "std/io";\nimport "pkg/digest";\n')

# 1. Known answers.
lines, body = [], []
inputs = [('empty', b'', '""'), ('abc', b'abc', '"abc"')]
body.append('    let million = message(0);')
body.append('    var ms = List[u8].with_capacity(1000000);')
body.append("    for (_ in 0..(1000000 as usize)) { ms.push('a' as u8); }")
for name in NAMES:
    for label, m, _ in inputs + [('ms', b'a' * 1000000, None)]:
        lines.append(f'{name} {ALGS[name](m).hex()}')
        arg = 'ms[..]' if label == 'ms' else f'"{"" if label == "empty" else "abc"}".as_bytes()'
        body.append(f'    {{ let d = digest.{name}({arg}); show("{name}", d[..]); }}')
for bits, n in ((128, 32), (256, 64)):
    for label, m, _ in inputs:
        lines.append(f'shake{bits} {shake(bits, m, n).hex()}')
        body.append(f'    {{ let d = digest.shake{bits}({'"".as_bytes()' if label == 'empty' else '"abc".as_bytes()'}, {n}); show("shake{bits}", d[..]); }}')
# Output longer than one block (rates 168 and 136): summarize with SHA-256.
for bits in (128, 256):
    lines.append(f'shake{bits}-400 {hashlib.sha256(shake(bits, b"abc", 400)).hexdigest()}')
    body.append(f'    {{ let d = digest.shake{bits}("abc".as_bytes(), 400); let s = digest.sha256(d[..]); show("shake{bits}-400", s[..]); }}')
lines.append('shake128-0 0')
body.append('    { let d = digest.shake128("abc".as_bytes(), 0); io.print("shake128-0 {}\\n", d.len()); }')
body = [b for b in body if 'million' not in b]
src = header('''// FIPS 180-4, FIPS 202 and RFC 1321 known answers: each algorithm on the
// empty message, "abc" and one million 'a's. Keccak is the original
// padding (Keccak-256 of "" is c5d24601...). SHAKE output longer than one
// block is summarized with SHA-256.
''', lines) + HELPERS + '\npub fn main() {\n' + '\n'.join(body) + '\n}\n'
open(f'{out}/digest-known-answers.bhop', 'w').write(src)

# 2. Padding: every length 0..=300, digests chained and summarized with SHA-256.
lines, body = [], ['    let m = message(300);']
for name in NAMES:
    chain = b''.join(ALGS[name](msg(n)) for n in range(301))
    lines.append(f'{name} {hashlib.sha256(chain).hexdigest()}')
    body.append(f'''    {{
        var all = List[u8].new();
        for (n in 0..=(300 as usize)) {{
            let d = digest.{name}(m[..n]);
            for (b in d[..]) {{ all.push(b); }}
        }}
        let s = digest.sha256(all[..]);
        show("{name}", s[..]);
    }}''')
for bits in (128, 256):
    chain = b''.join(shake(bits, msg(n), 40) for n in range(301))
    lines.append(f'shake{bits} {hashlib.sha256(chain).hexdigest()}')
    body.append(f'''    {{
        var all = List[u8].new();
        for (n in 0..=(300 as usize)) {{
            let d = digest.shake{bits}(m[..n], 40);
            for (b in d[..]) {{ all.push(b); }}
        }}
        let s = digest.sha256(all[..]);
        show("shake{bits}", s[..]);
    }}''')
src = header('''// Every message length from 0 to 300 bytes, which crosses the padding
// boundaries of every block size and sponge rate. The digests of one
// algorithm are concatenated and summarized with SHA-256.
''', lines) + HELPERS + '\npub fn main() {\n' + '\n'.join(body) + '\n}\n'
open(f'{out}/digest-padding.bhop', 'w').write(src)

# 3. Hasher: sizes, chunked updates, reset after finish, copies.
SIZES = {'md5': (16, 64), 'sha1': (20, 64), 'sha224': (28, 64), 'sha256': (32, 64),
         'sha384': (48, 128), 'sha512': (64, 128), 'sha512_224': (28, 128), 'sha512_256': (32, 128)}
for n in NAMES:
    if n not in SIZES:
        bits = int(n[-3:])
        SIZES[n] = (bits // 8, 200 - bits // 4)
lines, body = [], ['    let m = message(1000);']
for name in NAMES:
    size, block = SIZES[name]
    m1000 = msg(1000)
    lines.append(f'{name} {size} {block} {ALGS[name](m1000).hex()} reset copy')
    body.append(f'''    {{
        let a = digest.Algorithm.{ENUM[name]};
        var h = digest.Hasher.new(a);
        var at: usize = 0;
        var step: usize = 1;
        while (at < m.len()) {{
            let end = if (at + step > m.len()) m.len() else at + step;
            h.update(m[at..end]);
            at = end;
            step = step % 150 + 7;
        }}
        let d = h.finish();
        io.print("{name} {{}} {{}} {{}}", h.algorithm().size(), a.block_size(), digest.hex(d[..]));
        h.update("abc".as_bytes());
        let r = h.finish();
        let want = digest.{name}("abc".as_bytes());
        if (digest.hex(r[..]) == digest.hex(want[..])) {{ io.print(" reset"); }}
        h.update(m[..500]);
        var c = h;
        h.update(m[500..]);
        c.update(m[500..]);
        let hd = h.finish();
        let cd = c.finish();
        if (digest.hex(hd[..]) == digest.hex(d[..]) && digest.hex(cd[..]) == digest.hex(d[..])) {{ io.print(" copy"); }}
        io.print("\\n");
    }}''')
src = header('''// A Hasher fed a 1000-byte message in uneven pieces gives the one-shot
// digest; finish() starts a new message; a copied Hasher continues
// independently. Each line is: name, size, block size, digest, and the
// results of the reset and copy checks.
''', lines) + HELPERS + '\npub fn main() {\n' + '\n'.join(body) + '\n}\n'
open(f'{out}/digest-hasher.bhop', 'w').write(src)

def literals_to_locals(path):
    src = open(path).read()
    decl = ''
    for name, lit in (('empty', '""'), ('abc', '"abc"')):
        if f'{lit}.as_bytes()' in src:
            src = src.replace(f'{lit}.as_bytes()', f'{name}.as_bytes()')
            decl += f'    let {name} = {lit};\n'
    src = src.replace('pub fn main() {\n', 'pub fn main() {\n' + decl, 1)
    open(path, 'w').write(src)

for t in ('known-answers', 'padding', 'hasher'):
    literals_to_locals(f'{out}/digest-{t}.bhop')
