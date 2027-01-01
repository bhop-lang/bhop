"""Scalar source forms and independent Python oracles for vector-corpus.py.

Each case is a real function, not an iteration count or an input distribution.
The oracle receives two equal-length sequences and two runtime thresholds.
"""
from dataclasses import dataclass
from functools import reduce
from itertools import accumulate, combinations, product
from operator import xor
from typing import Callable


@dataclass(frozen=True)
class Case:
    family: str
    label: str
    body: str
    oracle: Callable
    outputs: int = 1  # 0: write a mutable destination, checked byte for byte
    helper: str = ''  # NAME is replaced with this case's private helper name
    dtype: str = 'u8'
    required: bool = False
    helper_required: bool = False

    @property
    def name(self):
        return f'v_{self.family}_{self.label}'

    def source(self):
        result = {0: '', 1: 'i64', 2: '(i64, i64)', 3: '(i64, i64, i64)'}[self.outputs]
        dest = ', dst: []mut u8' if not self.outputs else ''
        args = f'a: []{self.dtype}, b: []{self.dtype}, p: u8, q: u8{dest}'
        return (f'{self.helper}\n@used @noinline fn {self.name}({args}) {result} {{\n'
                f'    {self.body}\n}}\n').replace('NAME', self.name + '_inner')


# Write reference predicates independently rather than evaluating translated BH.
PREDICATES = {
    'equal': ('x == p', lambda x, p, q: x == p),
    'different': ('x != p', lambda x, p, q: x != p),
    'lower': ('x < p', lambda x, p, q: x < p),
    'reversed': ('q > x', lambda x, p, q: x < q),
    'pair': ('x == p || x == q', lambda x, p, q: x in (p, q)),
    'between': ('x >= p && x < q', lambda x, p, q: p <= x < q),
    'closed': ('p <= x && x <= q', lambda x, p, q: p <= x <= q),
    'outside': ('x < p || x >= q', lambda x, p, q: not p <= x < q),
    'digit': ("x >= b'0' && x <= b'9'", lambda x, p, q: 48 <= x < 58),
    'printable': ('x >= 32 && x < 127', lambda x, p, q: 32 <= x <= 126),
    'except': ('x != p && x != q', lambda x, p, q: x not in (p, q)),
    'hole': ('x < q && x != p', lambda x, p, q: x < q and x != p),
    'range_key': ('(x >= p && x < q) || x == 95', lambda x, p, q: x == 95 or p <= x < q),
    'key_range': ('x == p || (x >= 48 && x < 58)', lambda x, p, q: x == p or 48 <= x <= 57),
    'letters': ('(x >= 65 && x < 91) || (x >= 97 && x < 123)', lambda x, p, q: chr(x) in 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz'),
    'space': ('x == 32 || (x >= 9 && x <= 13)', lambda x, p, q: x in (9, 10, 11, 12, 13, 32)),
    'masked': ('(x & 15) == (p & 15)', lambda x, p, q: x % 16 == p % 16),
    'hex': ('(x >= 48 && x <= 57) || ((x | 32) >= 97 && (x | 32) <= 102)', lambda x, p, q: chr(x) in '0123456789ABCDEFabcdef'),
    'negated': ('!(x < p || x >= q)', lambda x, p, q: p <= x < q),
    'gated': ('(x == p || x == q) && x < 128', lambda x, p, q: x in (p, q) and x < 128),
}


def predicates():
    for key, (expr, test) in PREDICATES.items():
        def count(a, b, p, q, test=test):
            return sum(test(x, p, q) for x in a)

        def first(a, b, p, q, test=test):
            return next((i for i, x in enumerate(a) if test(x, p, q)), len(a))

        # Same predicate in different CFGs. Only require SIMD where the full
        # slice and one pure predicate chain are visible to the matcher.
        for form, loop in {
            'each': 'for (x in a) { if (TEST) { n += 1; } }',
            'indexed': 'for (i in 0..a.len()) { let x = a[i]; if (TEST) { n += 1; } }',
            'while': 'var i: i64 = 0; while (i < a.len()) { let x = a[i]; if (TEST) { n += 1; } i += 1; }',
            'continue': 'for (x in a) { if (!(TEST)) { continue; } n += 1; }',
            'expression': 'for (x in a) { n += if (TEST) 1 else 0; }',
        }.items():
            body = 'var n: i64 = 0; ' + loop.replace('TEST', expr) + ' return n;'
            yield Case('count', form + '_' + key, body, count, required=form == 'each' and key in REQUIRED)
        for form, loop in [('pair', 'for (i, x in a) {'), ('range', 'for (i in 0..a.len()) { let x = a[i];')]:
            body = f'{loop} if ({expr}) {{ return i; }} }} return a.len();'
            yield Case('search', form + '_' + key, body, first, required=key in REQUIRED)
        for mode in ('inline', 'noinline'):
            helper = f'@{mode} fn NAME(x: u8, p: u8, q: u8) bool {{ return {expr}; }}'
            body = 'var n: i64 = 0; for (x in a) { if (NAME(x, p, q)) { n += 1; } } return n;'
            yield Case('calls', mode + '_' + key, body, count, helper=helper)


REQUIRED = {'equal', 'lower', 'pair', 'between', 'closed', 'digit', 'printable', 'space',
            'range_key', 'key_range', 'different', 'except', 'outside', 'negated'}


# Each recurrence has its own live-out. Never combine independent outputs
# in a checksum: a disappearing second recurrence must fail the test.
REDUCTIONS = {
    'sum': (0, 'V += x as i64;', lambda a, b, p, q: sum(a)),
    'hits': (0, 'if (x == p) { V += 1; }', lambda a, b, p, q: a.count(p)),
    'lower': (0, 'if (x < q) { V += 1; }', lambda a, b, p, q: sum(x < q for x in a)),
    'xor': (0, 'V ^= x as i64;', lambda a, b, p, q: reduce(xor, a, 0)),
    'min': (256, 'if ((x as i64) < V) { V = x as i64; }', lambda a, b, p, q: min(a, default=256)),
    'max': (-1, 'if ((x as i64) > V) { V = x as i64; }', lambda a, b, p, q: max(a, default=-1)),
    'dot': (0, 'V += (x as i64) * (b[i] as i64);', lambda a, b, p, q: sum(x*y for x, y in zip(a, b))),
    'moment': (0, 'V += (x as i64) * (x as i64);', lambda a, b, p, q: sum(x*x for x in a)),
    'position': (0, 'V += i * (x as i64);', lambda a, b, p, q: sum(i*x for i, x in enumerate(a))),
    'last': (-1, 'if (x >= p) { V = i; }', lambda a, b, p, q: max((i for i, x in enumerate(a) if x >= p), default=-1)),
    'distance': (0, 'V += (x ^ b[i]) as i64;', lambda a, b, p, q: sum(x^y for x, y in zip(a, b))),
    'changes': (0, 'if (i > 0 && x != a[i - 1]) { V += 1; }', lambda a, b, p, q: sum(x != y for x, y in zip(a, a[1:]))),
}


def multi_work():
    for arity in (2, 3):
        for keys in combinations(REDUCTIONS, arity):
            names = 'uvw'[:arity]
            parts = [REDUCTIONS[k] for k in keys]
            init = ' '.join(f'var {v}: i64 = {r[0]};' for v, r in zip(names, parts))
            work = ' '.join(r[1].replace('V', v) for v, r in zip(names, parts))
            body = f'{init}\n    for (i, x in a) {{ {work} }}\n    return ({", ".join(names)});'
            yield Case('dual' if arity == 2 else 'triple', '_'.join(keys), body,
                       lambda a, b, p, q, parts=parts: tuple(r[2](a, b, p, q) for r in parts), arity,
                       required='last' not in keys)


def nested():
    # Rectangular, triangular, ragged, transposed, and three-level tiled
    # iteration. The oracle builds the index stream independently.
    shapes = {
        'rows': ('for (r in 0..rows) { for (c in 0..w) { let i = r*w+c; WORK } }',
                 lambda n, w: range(n//w*w)),
        'columns': ('for (c in 0..w) { for (r in 0..rows) { let i = r*w+c; WORK } }',
                    lambda n, w: (i for c in range(w) for i in range(c, n//w*w, w))),
        'triangle': ('for (r in 0..rows) { for (c in 0..(r%w+1)) { let i = r*w+c; WORK } }',
                     lambda n, w: (i for i in range(n//w*w) if i%w <= (i//w)%w)),
        'ragged': ('for (r in 0..(rows+1)) { for (c in 0..w) { let i = r*w+c; if (i >= a.len()) { break; } WORK } }',
                   lambda n, w: range(n)),
        'tiles': ('for (t in 0..((rows+2)/3)) { for (c in 0..w) { for (j in 0..3 as i64) { let r = t*3+j; if (r >= rows) { continue; } let i = r*w+c; WORK } } }',
                  lambda n, w: sorted(range(n//w*w), key=lambda i: (i//(3*w), i%w, i//w))),
        'window': ('for (r in 0..rows) { for (c in 0..w) { let i = r+c; WORK } }',
                   lambda n, w: (i for r in range(n//w) for i in range(r, r+w))),
    }
    for (shape, (loop, indices)), (op, (seed, work, oracle)) in product(shapes.items(), REDUCTIONS.items()):
        if op == 'changes':  # compute changes in visit order, not storage order
            work = 'if (prev >= 0 && prev != (x as i64)) { V += 1; } prev = x as i64;'
        elif op in ('last', 'position'):
            work = 'if (x >= p) { V = visit; }' if op == 'last' else work.replace('i *', 'visit *')
        extra = 'var prev: i64 = -1;' if op == 'changes' else ''
        if op in ('last', 'position'):
            extra = 'var visit: i64 = 0;'
            work += ' visit += 1;'
        body = f'let w = 1 + ((q as i64) % 33); let rows = a.len() / w; var v: i64 = {seed}; {extra}\n    '
        body += loop.replace('WORK', 'let x = a[i]; ' + work.replace('V', 'v')) + '\n    return v;'

        def reference(a, b, p, q, indices=indices, oracle=oracle):
            order = list(indices(len(a), 1 + q % 33))
            return oracle([a[i] for i in order], [b[i] for i in order], p, q)
        yield Case('nested', shape + '_' + op, body, reference,
                   required=shape in ('rows', 'window', 'triangle') and op in ('sum', 'xor', 'min', 'max', 'hits', 'lower'))

    # An outer loop calls a function containing one or two loops. Attribute
    # the helper's SIMD separately; it says nothing about the outer loop.
    for key in ('equal', 'between', 'digit', 'letters', 'pair', 'range_key'):
        expr, test = PREDICATES[key]
        for mode, depth in product(('inline', 'noinline'), (1, 2)):
            inner = f'for (x in part) {{ if ({expr}) {{ n += 1; }} }}'
            if depth == 2:
                inner = 'for (j in 0..part.len()) { for (k in 0..(j+1)) { let x = part[k]; if (' + expr + ') { n += 1; } } }'
            helper = f'@{mode} fn NAME(part: []u8, p: u8, q: u8) i64 {{ var n: i64 = 0; {inner} return n; }}'
            body = '''var total: i64 = 0; var best: i64 = 0; var start: i64 = 0;
    while (start < a.len()) {
        let stop = if (a.len() - start < 31) a.len() else start + 31;
        let n = NAME(a[start..stop], p, q);
        total += n; if (n > best) { best = n; } start = stop;
    }
    return (total, best);'''

            def reference(a, b, p, q, depth=depth, test=test):
                chunks = [a[i:i+31] for i in range(0, len(a), 31)]
                counts = [sum((len(row)-j if depth == 2 else 1) for j, x in enumerate(row) if test(x, p, q)) for row in chunks]
                return sum(counts), max(counts, default=0)
            yield Case('nested_call', f'{mode}_depth{depth}_{key}', body, reference, 2, helper,
                       helper_required=mode == 'noinline' and (key == 'equal' or (depth == 1 and key in REQUIRED)))


def chunk_work():
    # Reset several independent accumulators per row and consume all of them
    # before advancing. An inlined body must vectorize in its caller.
    for mode in ('direct', 'inline', 'noinline'):
        for keys in [('hits', 'lower'), ('sum', 'max'), ('min', 'max', 'xor'), ('sum', 'hits', 'lower')]:
            parts = [REDUCTIONS[k] for k in keys]
            names = 'uvw'[:len(keys)]
            init = ' '.join(f'var {v}: i64 = {r[0]};' for v, r in zip(names, parts))
            work = ' '.join(r[1].replace('V', v) for v, r in zip(names, parts))
            combine = ' + '.join(f'{v} * {weight}' for v, weight in zip(names, (1, 17, 311)))
            local = f'{init} for (x in part) {{ {work} }}'
            helper = ''
            action = f'{local} let score = {combine};'
            if mode != 'direct':
                helper = f'@{mode} fn NAME(part: []u8, p: u8, q: u8) i64 {{ {local} return {combine}; }}'
                action = 'let score = NAME(part, p, q);'
            body = f'''var total: i64 = 0; var best: i64 = 0; var start: i64 = 0;
    while (start < a.len()) {{
        let stop = if (a.len() - start < 49) a.len() else start + 49;
        {action.replace('part', 'a[start..stop]')}
        total += score; if (score > best) {{ best = score; }} start = stop;
    }}
    return (total, best);'''

            def reference(a, b, p, q, parts=parts):
                scores = [sum(w*r[2](a[i:i+49], [], p, q) for w, r in zip((1, 17, 311), parts))
                          for i in range(0, len(a), 49)]
                return sum(scores), max(scores, default=0)
            yield Case('chunk', mode + '_' + '_'.join(keys), body, reference, 2, helper,
                       required=mode != 'noinline', helper_required=mode == 'noinline')


def stores():
    maps = {
        'copy': ('x', lambda x, y, p: x),
        'xor': ('x ^ b[i]', lambda x, y, p: x ^ y),
        'wrap': ('x +% b[i]', lambda x, y, p: (x+y) % 256),
        'affine': ('x *% p +% b[i]', lambda x, y, p: (x*p+y) % 256),
        'min': ('if (x < b[i]) x else b[i]', lambda x, y, p: min(x, y)),
        'blend': ('if (x < p) x else b[i]', lambda x, y, p: x if x < p else y),
        'bits': ('(x & p) | (b[i] & (255 ^ p))', lambda x, y, p: (x & p) | (y & ~p)),
    }
    for (op, (value, transform)), layout in product(maps.items(), ('forward', 'reverse', 'strided', 'masked', 'scatter', 'prefix')):
        stmt = {
            'forward': 'dst[i] = v;', 'reverse': 'dst[a.len()-1-i] = v;',
            'strided': 'if (i % 3 == 0) { dst[i] = v; }', 'masked': 'if (x < q) { dst[i] = v; }',
            'scatter': 'dst[(b[i] as i64) % a.len()] = v;',
            'prefix': 'dst[i] = if (i == 0) v else v +% dst[i-1];',
        }[layout]
        body = f'for (i, x in a) {{ let v = {value}; {stmt} }}'

        def reference(a, b, p, q, layout=layout, transform=transform):
            out = [transform(x, y, p) for x, y in zip(a, b)]
            if layout == 'reverse': return out[::-1]
            if layout == 'strided': return [v if i % 3 == 0 else 173 for i, v in enumerate(out)]
            if layout == 'masked': return [v if x < q else 173 for x, v in zip(a, out)]
            if layout == 'prefix': return [x % 256 for x in accumulate(out)]
            if layout == 'scatter':
                dst = [173] * len(a)
                for y, v in zip(b, out): dst[y % len(a)] = v
                return dst
            return out
        yield Case('store', layout + '_' + op, body, reference, 0,
                   required=layout in ('forward', 'prefix', 'masked') and op in ('copy', 'xor', 'wrap', 'min'))


def numeric():
    for dtype in ('i16', 'u16', 'i32', 'u32', 'i64', 'f32', 'f64'):
        for op, (expr, ref) in {
            'sum': ('x', lambda x, y: x), 'dot': ('x * b[i]', lambda x, y: x*y),
            'squares': ('x * x', lambda x, y: x*x), 'minimum': ('if (x < b[i]) x else b[i]', min),
            'l1': ('if (x < b[i]) b[i]-x else x-b[i]', lambda x, y: abs(x-y)),
        }.items():
            # Inputs are small integers; all intermediates are exact even for f32.
            acc = dtype if dtype in ('f32', 'f64', 'i64') else 'i64'
            term = f'({expr}) as i64' if acc != dtype else expr
            result = 's' if acc == 'i64' else 's as i64'
            body = f'var s: {acc} = 0; for (i, x in a) {{ s += {term}; }} return {result};'
            yield Case('numeric', dtype + '_' + op, body,
                       lambda a, b, p, q, ref=ref: sum(ref(x, y) for x, y in zip(a, b)), dtype=dtype,
                       required=op == 'sum' and dtype in ('i16', 'u16', 'i32', 'u32'))


def pipelines():
    # The first pass controls work in the next: different from independent
    # reductions sharing an induction variable. Exercise both pass orders.
    for key in ('equal', 'lower', 'digit', 'between', 'pair', 'range_key', 'masked', 'letters'):
        expr, test = PREDICATES[key]
        for form, step in {
            'break': 'if (TEST) { break; } total += b[i] as i64; count += 1;',
            'skip': 'if (TEST) { continue; } count += 1; total += b[i] as i64;',
            'rank': 'if (TEST) { count += 1; } total += count * (b[i] as i64);',
            'compact': 'if (TEST) { total += b[count] as i64; count += 1; }',
            'runs': 'if (TEST) { count += 1; if (count > total) { total = count; } } else { count = 0; }',
            'second_pass': 'if (TEST) { count += 1; }',
            'suffix': 'if (TEST) { count += 1; }',
            'partition': 'if (TEST) { count += 1; } else { total += count; }',
        }.items():
            body = 'var total: i64 = 0; var count: i64 = 0;\n    for (i, x in a) { ' + step.replace('TEST', expr) + ' }'
            if form == 'second_pass':
                body += '\n    for (i in 0..count) { total += (a[i] as i64) * (b[i] as i64); }'
            if form == 'suffix':
                body += '\n    for (i in count..a.len()) { total += a[i] as i64; }'
            body += '\n    return (count, total);'

            def reference(a, b, p, q, test=test, form=form):
                flags = [test(x, p, q) for x in a]
                n = sum(flags)
                if form == 'break':
                    end = flags.index(True) if n else len(flags)
                    return end, sum(b[:end])
                if form == 'skip': return len(a)-n, sum(y for hit, y in zip(flags, b) if not hit)
                if form == 'rank': return n, sum(r*y for r, y in zip(accumulate(flags), b))
                if form == 'compact': return n, sum(b[:n])
                if form == 'runs':
                    runs = ''.join('x' if hit else ' ' for hit in flags).split(' ')
                    return len(runs[-1]), max(map(len, runs))
                if form == 'second_pass': return n, sum(x*y for x, y in zip(a[:n], b))
                if form == 'suffix': return n, sum(a[n:])
                return n, sum(r for r, hit in zip(accumulate(flags), flags) if not hit)
            yield Case('pipeline', form + '_' + key, body, reference, 2)


def access_patterns():
    for label, (index, order) in {
        'backward': ('a.len()-1-i', lambda a, b: reversed(range(len(a)))),
        'stride2': ('(i*2)%a.len()', lambda a, b: [i*2 % len(a) for i in range(len(a))]),
        'gather': ('(b[i] as i64)%a.len()', lambda a, b: [x % len(a) for x in b]),
        'mirror': ('if (i < a.len()/2) i else a.len()-1-i', lambda a, b: [min(i, len(a)-1-i) for i in range(len(a))]),
        'broadcast': ('0', lambda a, b: [0]*len(a)),
        'rotate': ('(i+1)%a.len()', lambda a, b: list(range(1, len(a))) + ([0] if a else [])),
    }.items():
        for key in ('sum', 'hits', 'dot', 'position', 'distance', 'min', 'max', 'xor'):
            seed, step, ref = REDUCTIONS[key]
            body = f'var v: i64 = {seed}; for (i in 0..a.len()) {{ let j: i64 = {index}; let x = a[j]; {step.replace("V", "v")} }} return v;'
            yield Case('access', label + '_' + key, body,
                       lambda a, b, p, q, order=order, ref=ref: ref([a[i] for i in order(a, b)], b, p, q))


def cases():
    yield from predicates()
    yield from pipelines()
    yield from access_patterns()
    yield from multi_work()
    yield from chunk_work()
    yield from nested()
    yield from stores()
    yield from numeric()
