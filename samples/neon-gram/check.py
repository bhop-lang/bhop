"""Check complete row-major Gram outputs against scalar integer arithmetic."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("outputs", nargs="+", type=Path)
args = parser.parse_args()

channels, width = 129, 515
rows = [
    [((7919 * r + (1049 + 131 * r) * k) % 65521) % 61 - 30 for k in range(width)]
    for r in range(channels)
]
expected = [sum(x * y for x, y in zip(a, b)) for a in rows for b in rows]
for path in args.outputs:
    values = [int(line) for line in path.read_text().splitlines()]
    if len(values) != len(expected):
        raise SystemExit(f"{path}: expected {len(expected)} entries, got {len(values)}")
    for i, (got, want) in enumerate(zip(values, expected)):
        if got != want:
            r, c = divmod(i, channels)
            raise SystemExit(f"{path}: G[{r},{c}] expected {want}/64, got {got}/64")
    print(f"{path}: all {len(values)} entries exact")
