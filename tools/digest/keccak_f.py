"""Write pkg/digest/keccak.bhop: Keccak-f[1600] unrolled with constant lane indexes."""
import os
from reference import ROT

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
L = []
L.append('// Keccak-f[1600] (FIPS 202 3.3); lane (x, y) is a[x + 5 * y]. The steps')
L.append('// are unrolled with constant lane indexes, generated from the definitions.')
L.append('fn keccak_f(a: mut [25]u64) {')
L.append('    var b = [25]u64{};')
L.append('    for (round in 0..(24 as usize)) {')
L.append('        // theta')
for x in range(5):
    L.append(f'        let c{x} = a[{x}] ^ a[{x + 5}] ^ a[{x + 10}] ^ a[{x + 15}] ^ a[{x + 20}];')
for x in range(5):
    L.append(f'        let d{x} = c{(x + 4) % 5} ^ c{(x + 1) % 5}.rotate_left(1);')
for i in range(25):
    L.append(f'        a[{i}] ^= d{i % 5};')
L.append('        // rho and pi: lane (x, y) moves to (y, 2x + 3y)')
for x in range(5):
    for y in range(5):
        r = ROT[x][y]
        src = f'a[{x + 5 * y}]' + (f'.rotate_left({r})' if r else '')
        L.append(f'        b[{y + 5 * ((2 * x + 3 * y) % 5)}] = {src};')
L.append('        // chi')
for y in range(5):
    for x in range(5):
        i = x + 5 * y
        L.append(f'        a[{i}] = b[{i}] ^ (~b[{(x + 1) % 5 + 5 * y}] & b[{(x + 2) % 5 + 5 * y}]);')
L.append('        // iota')
L.append('        a[0] ^= KECCAK_RC[round];')
L.append('    }')
L.append('}')
open(os.path.join(ROOT, 'pkg', 'digest', 'keccak.bhop'), 'w').write('\n'.join(L) + '\n')
