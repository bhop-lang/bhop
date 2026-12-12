"""Reference digests for the pkg/digest conformance tests."""
import hashlib

RC = [0x0000000000000001, 0x0000000000008082, 0x800000000000808A, 0x8000000080008000,
      0x000000000000808B, 0x0000000080000001, 0x8000000080008081, 0x8000000000008009,
      0x000000000000008A, 0x0000000000000088, 0x0000000080008009, 0x000000008000000A,
      0x000000008000808B, 0x800000000000008B, 0x8000000000008089, 0x8000000000008003,
      0x8000000000008002, 0x8000000000000080, 0x000000000000800A, 0x800000008000000A,
      0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008]
M = (1 << 64) - 1
def rol(x, n): return ((x << n) | (x >> (64 - n))) & M if n else x
ROT = [[0, 36, 3, 41, 18], [1, 44, 10, 45, 2], [62, 6, 43, 15, 61], [28, 55, 25, 21, 56], [27, 20, 39, 8, 14]]
def f(a):  # a[x + 5y]
    for rc in RC:
        c = [a[x] ^ a[x+5] ^ a[x+10] ^ a[x+15] ^ a[x+20] for x in range(5)]
        d = [c[(x-1) % 5] ^ rol(c[(x+1) % 5], 1) for x in range(5)]
        a = [a[i] ^ d[i % 5] for i in range(25)]
        b = [0]*25
        for x in range(5):
            for y in range(5):
                b[y + 5*((2*x + 3*y) % 5)] = rol(a[x + 5*y], ROT[x][y])
        a = [b[i] ^ (~b[(i % 5 + 1) % 5 + 5*(i//5)] & b[(i % 5 + 2) % 5 + 5*(i//5)]) for i in range(25)]
        a[0] ^= rc
    return a
def sponge(msg, rate, pad, n):
    a = [0]*25
    m = bytearray(msg) + bytes([pad]) + bytes((-len(msg) - 1) % rate)
    m[-1] |= 0x80
    for o in range(0, len(m), rate):
        for i in range(rate // 8):
            a[i] ^= int.from_bytes(m[o+8*i:o+8*i+8], 'little')
        a = f(a)
    out = b''
    while len(out) < n:
        out += b''.join(x.to_bytes(8, 'little') for x in a[:rate//8])
        a = f(a)
    return out[:n]
def keccak(bits, msg): return sponge(msg, 200 - bits // 4, 0x01, bits // 8)

ALGS = {
    'md5': lambda m: hashlib.md5(m).digest(),
    'sha1': lambda m: hashlib.sha1(m).digest(),
    'sha224': lambda m: hashlib.sha224(m).digest(),
    'sha256': lambda m: hashlib.sha256(m).digest(),
    'sha384': lambda m: hashlib.sha384(m).digest(),
    'sha512': lambda m: hashlib.sha512(m).digest(),
    'sha512_224': lambda m: hashlib.new('sha512_224', m).digest(),
    'sha512_256': lambda m: hashlib.new('sha512_256', m).digest(),
    'sha3_224': lambda m: hashlib.sha3_224(m).digest(),
    'sha3_256': lambda m: hashlib.sha3_256(m).digest(),
    'sha3_384': lambda m: hashlib.sha3_384(m).digest(),
    'sha3_512': lambda m: hashlib.sha3_512(m).digest(),
    'keccak224': lambda m: keccak(224, m),
    'keccak256': lambda m: keccak(256, m),
    'keccak384': lambda m: keccak(384, m),
    'keccak512': lambda m: keccak(512, m),
}

if __name__ == '__main__':
    import os
    # Validate the sponge against hashlib before trusting its Keccak output.
    for n in [0, 1, 71, 72, 73, 135, 136, 137, 167, 168, 169, 500]:
        m = os.urandom(n)
        for bits in (224, 256, 384, 512):
            assert sponge(m, 200 - bits // 4, 0x06, bits // 8) == hashlib.new(f'sha3_{bits}', m).digest()
        assert sponge(m, 168, 0x1f, 400) == hashlib.shake_128(m).digest(400)
        assert sponge(m, 136, 0x1f, 300) == hashlib.shake_256(m).digest(300)
    # Published Keccak-256 values (Ethereum): "" and "abc".
    assert keccak(256, b'').hex() == 'c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470'
    assert keccak(256, b'abc').hex() == '4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45'
    print('reference sponge matches hashlib and published Keccak-256')
