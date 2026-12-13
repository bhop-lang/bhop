"""Write pkg/digest/tables.bhop: every constant from its definition."""
import hashlib, math, os
from reference import RC, ROT

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')

def primes(n):
    ps, k = [], 2
    while len(ps) < n:
        if all(k % p for p in ps): ps.append(k)
        k += 1
    return ps

def iroot(x, r):  # floor(x ** (1/r)) for big ints
    lo, hi = 0, 1 << (x.bit_length() // r + 1)
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if mid ** r <= x: lo = mid
        else: hi = mid - 1
    return lo

def frac_bits(p, r, bits):  # first `bits` bits of the fractional part of p^(1/r)
    return iroot(p << (r * bits), r) & ((1 << bits) - 1)

P = primes(80)
K256 = [frac_bits(p, 3, 32) for p in P[:64]]
K512 = [frac_bits(p, 3, 64) for p in P[:80]]
IV256 = [frac_bits(p, 2, 32) for p in P[:8]]
IV512 = [frac_bits(p, 2, 64) for p in P[:8]]
IV384 = [frac_bits(p, 2, 64) for p in P[8:16]]
IV224 = [x & 0xffffffff for x in IV384]  # FIPS 180-4 5.3.2: the low halves

# SHA-512/t IVs (FIPS 180-4 5.3.6): SHA-512 of "SHA-512/t" with IV ^ a5a5...
M = (1 << 64) - 1
def rotr(x, n): return ((x >> n) | (x << (64 - n))) & M
def sha512_raw(msg, iv):
    h = list(iv)
    m = bytearray(msg) + b'\x80'
    m += bytes((112 - len(m)) % 128) + (len(msg) * 8).to_bytes(16, 'big')
    for o in range(0, len(m), 128):
        w = [int.from_bytes(m[o+8*i:o+8*i+8], 'big') for i in range(16)]
        for i in range(16, 80):
            s0 = rotr(w[i-15], 1) ^ rotr(w[i-15], 8) ^ (w[i-15] >> 7)
            s1 = rotr(w[i-2], 19) ^ rotr(w[i-2], 61) ^ (w[i-2] >> 6)
            w.append((w[i-16] + s0 + w[i-7] + s1) & M)
        a, b, c, d, e, f, g, hh = h
        for i in range(80):
            t1 = (hh + (rotr(e, 14) ^ rotr(e, 18) ^ rotr(e, 41)) + ((e & f) ^ (~e & g)) + K512[i] + w[i]) & M
            t2 = ((rotr(a, 28) ^ rotr(a, 34) ^ rotr(a, 39)) + ((a & b) ^ (a & c) ^ (b & c))) & M
            a, b, c, d, e, f, g, hh = (t1 + t2) & M, a, b, c, (d + t1) & M, e, f, g
        h = [(x + y) & M for x, y in zip(h, [a, b, c, d, e, f, g, hh])]
    return h
assert b''.join(x.to_bytes(8, 'big') for x in sha512_raw(b'abc', IV512)) == hashlib.sha512(b'abc').digest()
IV_T = {t: sha512_raw(f'SHA-512/{t}'.encode(), [x ^ 0xa5a5a5a5a5a5a5a5 for x in IV512]) for t in (224, 256)}

# Published values, to catch a mistake in the derivations above.
assert K256[0] == 0x428a2f98 and K256[63] == 0xc67178f2
assert K512[79] == 0x6c44198c4a475817
assert IV256[0] == 0x6a09e667 and IV224[0] == 0xc1059ed8 and IV384[0] == 0xcbbb9d5dc1059ed8
assert IV_T[256][0] == 0x22312194fc2bf72c and IV_T[224][0] == 0x8c3d37c819544da2

MD5_K = [int(abs(math.sin(i + 1)) * 2**32) & 0xffffffff for i in range(64)]
assert MD5_K[0] == 0xd76aa478 and MD5_K[63] == 0xeb86d391
MD5_S = [7, 12, 17, 22] * 4 + [5, 9, 14, 20] * 4 + [4, 11, 16, 23] * 4 + [6, 10, 15, 21] * 4
RHO = [ROT[i % 5][i // 5] for i in range(25)]  # lane x + 5y

def table(name, ty, vals, width, per):
    rows = [', '.join(f'0x{v:0{width}x}' if width else str(v) for v in vals[i:i+per]) for i in range(0, len(vals), per)]
    return f'let {name}: [{len(vals)}]{ty} = [_]{{\n' + ''.join(f'    {r},\n' for r in rows) + '};\n'

src = '''// Constants of the digest algorithms, generated from their definitions:
// SHA-2 round constants and initial values from the cube and square roots of
// the first primes (FIPS 180-4 4.2, 5.3), the SHA-512/t initial values by the
// procedure of FIPS 180-4 5.3.6, MD5's sine table (RFC 1321 3.4), and
// Keccak's round constants and rotation offsets (FIPS 202 3.2).

'''
src += table('MD5_K', 'u32', MD5_K, 8, 8) + '\n'
src += table('MD5_S', 'u32', MD5_S, 0, 16) + '\n'
src += table('SHA256_K', 'u32', K256, 8, 8) + '\n'
src += table('SHA512_K', 'u64', K512, 16, 4) + '\n'
src += table('SHA224_IV', 'u32', IV224, 8, 8)
src += table('SHA256_IV', 'u32', IV256, 8, 8)
src += table('SHA384_IV', 'u64', IV384, 16, 4)
src += table('SHA512_IV', 'u64', IV512, 16, 4)
src += table('SHA512_224_IV', 'u64', IV_T[224], 16, 4)
src += table('SHA512_256_IV', 'u64', IV_T[256], 16, 4) + '\n'
src += '// Keccak-f[1600] round constants and the rho rotation of lane x + 5y.\n'
src += table('KECCAK_RC', 'u64', RC, 16, 4)
src += table('KECCAK_RHO', 'u32', RHO, 0, 5)
open(os.path.join(ROOT, 'pkg', 'digest', 'tables.bhop'), 'w').write(src)
