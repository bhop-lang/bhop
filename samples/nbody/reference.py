#!/usr/bin/env python3
"""Reference for nbody (samples/nbody/BRIEF.md):
python3 reference.py <bodies> <steps> <every> <seed>"""
import math
import sys
from decimal import Decimal

EPS2 = 0.01
DT = 0.001
HALF = DT * 0.5
BLOCK = 1024
LIMITS = [("bodies", 2, 1_000_000), ("steps", 0, 1_000_000_000),
          ("every", 1, 1_000_000_000), ("seed", 0, (1 << 64) - 1)]


def parse_args(argv):
    if len(argv) != 4:
        sys.stderr.write("usage: nbody <bodies> <steps> <every> <seed>\n")
        sys.exit(2)
    out = []
    for (name, lo, hi), arg in zip(LIMITS, argv):
        if not (arg.isascii() and arg.isdigit()) or not lo <= int(arg) <= hi:
            sys.stderr.write(f"nbody: bad {name} '{arg}'\n")
            sys.exit(2)
        out.append(int(arg))
    return out


class Lcg:
    def __init__(self, seed):
        self.s = seed

    def next(self):
        self.s = (self.s * 6364136223846793005 + 1442695040888963407) % (1 << 64)
        return float(self.s >> 11) * (1.0 / 9007199254740992.0)


def initial(n, seed):
    g = Lcg(seed)
    px, py, pz, vx, vy, vz, m = ([0.0] * n for _ in range(7))
    for i in range(n):
        px[i] = 2.0 * g.next() - 1.0
        py[i] = 2.0 * g.next() - 1.0
        pz[i] = 2.0 * g.next() - 1.0
        vx[i] = (2.0 * g.next() - 1.0) * 0.1
        vy[i] = (2.0 * g.next() - 1.0) * 0.1
        vz[i] = (2.0 * g.next() - 1.0) * 0.1
        m[i] = (0.5 + g.next()) / float(n)
    return px, py, pz, vx, vy, vz, m


def accelerations(px, py, pz, m):
    n = len(m)
    ax, ay, az = [0.0] * n, [0.0] * n, [0.0] * n
    sqrt = math.sqrt
    for i in range(n):
        xi, yi, zi = px[i], py[i], pz[i]
        sx = sy = sz = 0.0
        for j in range(n):
            if j == i:
                continue
            dx = px[j] - xi
            dy = py[j] - yi
            dz = pz[j] - zi
            r2 = dx * dx + dy * dy + dz * dz + EPS2
            s = m[j] / (r2 * sqrt(r2))
            sx = sx + dx * s
            sy = sy + dy * s
            sz = sz + dz * s
        ax[i], ay[i], az[i] = sx, sy, sz
    return ax, ay, az


def body_energy(px, py, pz, vx, vy, vz, m, i):
    n = len(m)
    v2 = vx[i] * vx[i] + vy[i] * vy[i] + vz[i] * vz[i]
    k = 0.5 * m[i] * v2
    xi, yi, zi = px[i], py[i], pz[i]
    w = 0.0
    for j in range(i + 1, n):
        dx = px[j] - xi
        dy = py[j] - yi
        dz = pz[j] - zi
        r2 = dx * dx + dy * dy + dz * dz + EPS2
        w = w + m[j] / math.sqrt(r2)
    return k - m[i] * w


def energy(px, py, pz, vx, vy, vz, m):
    n = len(m)
    sums = []
    for lo in range(0, n, BLOCK):
        acc = 0.0
        for i in range(lo, min(lo + BLOCK, n)):
            acc = acc + body_energy(px, py, pz, vx, vy, vz, m, i)
        sums.append(acc)
    while len(sums) > 1:
        sums = [sums[k] + sums[k + 1] if k + 1 < len(sums) else sums[k]
                for k in range(0, len(sums), 2)]
    return sums[0]


def e(x):
    """{:.8e}: nine significant digits."""
    return f"{x:.8e}"


def exact(x):
    """{:e}: the shortest digits that read back as x, in scientific notation."""
    sign, digits, exp = Decimal(repr(x)).normalize().as_tuple()
    d = "".join(map(str, digits))
    point = exp + len(d) - 1
    mant = d[0] + ("." + d[1:] if len(d) > 1 else "")
    return f"{'-' if sign else ''}{mant}e{'-' if point < 0 else '+'}{abs(point):02}"


def main():
    n, steps, every, seed = parse_args(sys.argv[1:])
    px, py, pz, vx, vy, vz, m = initial(n, seed)
    out = sys.stdout
    out.write(f"step 0 energy {e(energy(px, py, pz, vx, vy, vz, m))}\n")
    ax, ay, az = accelerations(px, py, pz, m)
    for step in range(1, steps + 1):
        for i in range(n):
            vx[i] = vx[i] + ax[i] * HALF
            vy[i] = vy[i] + ay[i] * HALF
            vz[i] = vz[i] + az[i] * HALF
            px[i] = px[i] + vx[i] * DT
            py[i] = py[i] + vy[i] * DT
            pz[i] = pz[i] + vz[i] * DT
        ax, ay, az = accelerations(px, py, pz, m)
        for i in range(n):
            vx[i] = vx[i] + ax[i] * HALF
            vy[i] = vy[i] + ay[i] * HALF
            vz[i] = vz[i] + az[i] * HALF
        if step % every == 0 or step == steps:
            out.write(f"step {step} energy {e(energy(px, py, pz, vx, vy, vz, m))}\n")
    for i in range(min(n, 4)):
        out.write(f"body {i} position {exact(px[i])} {exact(py[i])} {exact(pz[i])} "
                  f"velocity {exact(vx[i])} {exact(vy[i])} {exact(vz[i])}\n")


if __name__ == "__main__":
    main()
