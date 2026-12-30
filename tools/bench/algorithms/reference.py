"""Regenerate the fixed workload answers independently of either timed binary."""
from functools import cache
import hashlib
from heapq import heappop, heappush


def symbols(state):
    result = []
    for _ in range(768):
        state = (1664525 * state + 1013904223) % (1 << 32)
        result.append(state >> 30)
    return result


def alignments():
    a, b = symbols(17), symbols(53)
    # Previous-row copies keep the recurrences independent of in-place update order.
    lcs = [0] * 769
    edit = list(range(769))
    local = [0] * 769
    peak = 0
    for i, x in enumerate(a, 1):
        l, e, s = [0], [i], [0]
        for j, y in enumerate(b):
            l.append(max(l[-1], lcs[j+1], lcs[j] + (x == y)))
            e.append(min(e[-1]+1, edit[j+1]+1, edit[j]+(x != y)))
            s.append(max(0, s[-1]-2, local[j+1]-2, local[j]+(3 if x == y else -2)))
        lcs, edit, local = l, e, s
        peak = max(peak, max(s))
    return {"lcs": lcs[-1], "levenshtein": edit[-1], "smith-waterman": peak}


def cost(i, j):
    return 1 + (43*i + 79*j + 13*i*j) % 97


def shortest_paths():
    total = 0
    for source in range(96):
        # All edge weights are positive, so repeated Dijkstra is a second APSP oracle.
        dist = [float("inf")] * 96
        dist[source] = 0
        queue = [(0, source)]
        while queue:
            d, i = heappop(queue)
            if d != dist[i]:
                continue
            for j in range(96):
                via = d + cost(i, j)
                if via < dist[j]:
                    dist[j] = via
                    heappush(queue, (via, j))
        total += sum(dist)
    return total


def answers():
    values = alignments()
    best = [0] * 4097
    for i in range(192):
        w, v = 1 + i*71 % 157, 1 + i*53 % 113
        best[w:] = [max(a, b+v) for a, b in zip(best[w:], best)]
    values["knapsack"] = best[-1]

    bits = 1
    for i in range(96):
        bits |= bits << (7 * (1 + i*31 % 89))
    values["subset-sum"] = (bits & ((1 << 8193)-1)).bit_count()
    values["floyd-warshall"] = shortest_paths()
    dim = [2 + i*47 % 83 for i in range(113)]

    @cache
    def chain(i, j):
        if j == i+1:
            return 0
        return min(chain(i,k) + chain(k,j) + dim[i]*dim[k]*dim[j] for k in range(i+1,j))

    @cache
    def tour(city, remaining):
        if not remaining:
            return cost(city, 0)
        return min(cost(city,j+1) + tour(j+1, remaining ^ (1 << j))
                   for j in range(13) if remaining & (1 << j))

    values["matrix-chain"] = chain(0, 112)
    values["held-karp"] = tour(0, (1 << 13)-1)
    # Known counts: pi(250000), pi(1000000), and all solutions (including symmetries) for 12 queens.
    values.update({"primes": 22044, "primes-wheel": 78498, "n-queens": 14200})
    chunk = bytes(((i * 31 + 17) & 0xff) for i in range(4096))
    h = hashlib.md5()
    for _ in range(256):
        h.update(chunk)
    values["md5"] = int.from_bytes(h.digest()[:4], "little") & 0x7fffffff
    return values
