# nbody

A gravitational N-body simulation: data-parallel numerics. The forces are
computed by `par.map` over an immutable system context. Each worker returns
private acceleration or integration values; only the controller installs them.
Allocation-free kernel helpers calculate forces and energy; vectors are the
language's SIMD vectors, and total energy uses deterministic `par.reduce`.
No device-dispatch API or CPU/GPU equivalence is assumed. The output is the same, to the last bit, whatever the number
of worker threads.

## Usage

```
nbody <bodies> <steps> <every> <seed>
```

- With fewer or more than four arguments, it writes
  `usage: nbody <bodies> <steps> <every> <seed>` and a line feed to
  standard error and exits with status 2.
- Each argument is one or more ASCII digits (no sign), a decimal number
  in this range:

  | Argument | Range |
  |---|---|
  | `bodies` | 2 to 1000000 |
  | `steps` | 0 to 1000000000 |
  | `every` | 1 to 1000000000 |
  | `seed` | 0 to 18446744073709551615 (2^64 - 1) |

  The first argument, from the left, that is not writes
  `nbody: bad <name> '<argument>'` and a line feed to standard error, with
  the name from the table, and exits with status 2.
- Otherwise it runs the simulation, writes the output below to standard
  output, and exits with status 0.

## Arithmetic

All numbers are `f64`, and every formula below is evaluated exactly as
written: operators of equal precedence group to the left, nothing is
reassociated, and nothing is fused into a multiply-add. `sqrt` is the
correctly rounded square root. So the results are determined to the last
bit, and the expected output is exact. A vector type may hold a body's
three coordinates, since lane-wise arithmetic gives the same bits as
the three scalar operations; a sum over the lanes is written out in the
order given.

The constants are `EPS2 = 0.01`, `DT = 0.001` and `HALF = 0.0005`
(`DT * 0.5`), each the `f64` nearest to the decimal.

## Initial conditions

A 64-bit linear congruential generator with state *s*, starting at
`seed`, gives each number *u* by

```
s = (s * 6364136223846793005 + 1442695040888963407) mod 2^64
u = (s >> 11) / 2^53
```

where `s >> 11` converts to `f64` exactly, so *u* is in [0, 1). Body
*i*, for *i* from 0 to *n* - 1 in order, takes seven numbers *u1* to
*u7*:

```
p = (2.0 * u1 - 1.0, 2.0 * u2 - 1.0, 2.0 * u3 - 1.0)
v = ((2.0 * u4 - 1.0) * 0.1, (2.0 * u5 - 1.0) * 0.1, (2.0 * u6 - 1.0) * 0.1)
m = (0.5 + u7) / n
```

with *n* converted to `f64`.

## Accelerations

The acceleration of body *i* starts at (0, 0, 0) and adds a term for
each body *j* ≠ *i*, with *j* ascending:

```
d  = p[j] - p[i]                      (each coordinate)
r2 = d.x * d.x + d.y * d.y + d.z * d.z + EPS2
s  = m[j] / (r2 * sqrt(r2))
a  = a + d * s                        (each coordinate)
```

Each body's acceleration is returned by a `par.map` callback. Workers read the
same stable positions and masses; the controller installs the returned list.

## Integration

The accelerations are computed once before the first step. Each step is
a kick, a drift and a kick (leapfrog), with every body updated in two
private-result maps around a new computation of the accelerations. After the
first map returns position/velocity pairs, the controller installs them before
recomputing accelerations. It then installs the second map's velocities:

```
for each body:  v = v + a * HALF;  p = p + v * DT     (each coordinate)
a = accelerations of every body, from the new positions
for each body:  v = v + a * HALF
```

## Energy

The energy of body *i* is its kinetic energy less its share of the
potential energy, over the bodies after it:

```
k = 0.5 * m[i] * (v.x * v.x + v.y * v.y + v.z * v.z)
w = 0.0, then for each j from i + 1 to n - 1, ascending:
    d  = p[j] - p[i]
    r2 = d.x * d.x + d.y * d.y + d.z * d.z + EPS2
    w  = w + m[j] / sqrt(r2)
e[i] = k - m[i] * w
```

The total energy is the sum of `e[i]` in this order: the bodies are cut
into blocks of 1024 consecutive indices, the last of which may be
shorter; each block is summed from 0.0, left to right; then the blocks'
sums are combined level by level, each level adding adjacent pairs left
to right, `left + right`, with an odd last sum passing up to the next
level unchanged. This is the order of `par.reduce` (std, section 3), so
the reduction's result does not depend on the number of threads. The
energy is only printed; it never feeds back into the simulation.

## Output

```
step 0 energy <E>
step <k> energy <E>
...
body <i> position <x> <y> <z> velocity <x> <y> <z>
```

- The first line is the total energy before the first step. Then, after
  each step *k* that is a multiple of `every`, and after the last step
  when it is not, a line gives the total energy at that point.
- After the last step, a line for each of the first four bodies (all of
  them when there are fewer) gives its position and velocity.
- An energy is printed as `{:.8e}` prints an `f64`: nine significant
  digits in scientific notation, such as `-1.59669851e-01`. Rounded so,
  it hides the last bits of the sum.
- A position or velocity is printed as `{:e}` prints an `f64`: the
  shortest digits that read back as the same number, in scientific
  notation, such as `-2.4779169338457552e-01` or `1e-01`. So these are
  checked to the last bit.

## Expected output

For each test, `tests/<name>.args` holds the arguments, one per line.
`nbody` run with them must write `<name>.stdout` to standard output and
`<name>.stderr` to standard error, and exit with the status in
`<name>.status`, all exactly, with any number of worker threads.
`python3 tests.py check ./nbody` runs every test, and
`python3 tests.py gen` regenerates them from the cases listed in
`tests.py` and `reference.py`, which implements this brief.

The tests run from 2 to 300 bodies for up to 2000 steps, where a
difference in the order of the arithmetic shows in the printed positions
and velocities; 1100 bodies, whose energy sums two blocks; and 4500
bodies for 5 steps, five blocks, as the scale case. `scale` takes the reference about a
minute; the app should take under a second on a few cores.
