"""Where the absence of an implicit conversion matters (2.7, 3.10, 5.6)."""

from itertools import product

from cases import Case, INVALID


def comparisons(spec):
    # Equal-valued expressions whose *typing* differs. Include the exact
    # literal example and both orders; no defaulting before the operator.
    def operands(name, value, ty):
        yield 'literal', 'untyped', '', value
        yield 'constant', 'untyped', f'const {name} = {value};', name
        yield 'let', 'typed', f'let {name} = {value};', name
        yield 'annotated', 'typed', f'const {name}: {ty} = {value};', name
        yield 'as', 'typed', '', f'({value} as {ty})'

    for f, i in product(operands('f', '1.0', 'f64'), operands('n', '2', 'i64')):
        error = spec.numeric_comparisons[f[1], i[1]]
        for op in spec.comparisons:
            for left, right, order in [(f, i, 'float-first'), (i, f, 'integer-first')]:
                expr = f'{left[3]} {op} {right[3]}'
                body = f'{f[2]} {i[2]} return {expr};'
                key = f'comparisons/{order}/{left[0]}/{right[0]}/{op}'
                yield Case(key, f'fn cmp$() bool {{ {body} }}', error)
    for op in spec.comparisons:
        for x, y in [('1.0', '2'), ('2', '1.0')]:
            # Exact small integer values, compared independently of Bhop.
            a, b = int(x[0]), int(y[0])
            truth = {'==': a == b, '!=': a != b, '<': a < b, '>': a > b, '<=': a <= b, '>=': a >= b}
            yield Case(f'comparison-result/{x}/{op}/{y}', f'fn cmp$() bool {{ return {x} {op} {y}; }}',
                       runtime='cmp$() == ' + str(truth[op]).lower())


def implicit(spec, full, a, b, decl='', *, identity=False, wrap=False):
    # No non-identity conversion between typed scalars, even for an
    # exactly representable value or a widening that cannot trap.
    error = '' if identity or wrap else 'type-mismatch'
    key = f'implicit/{a}/{b}'
    head = f'{decl} fn use$(x: {a})'
    yield Case(key + '/let', f'{head} {{ let z: {b} = x; }}', error)
    for mode, (prefix, marker) in spec.modes.items():
        # Optional injection would create a temporary, forbidden at mut.
        expected = 'type-mismatch' if mode == 'mut' and wrap else error
        yield Case(key + '/' + mode, f'{decl} fn take$(y: {prefix}{b}) {{}} '
                   f'fn use$(x: {prefix}{a}) {{ take$({marker}x); }}', expected)
    if full:
        yield Case(key + '/return', f'{head} {b} {{ return x; }}', error)
        yield Case(key + '/assign', f'{decl} fn use$(x: {a}, z: mut {b}) {{ z = x; }}', error)
        yield Case(key + '/field', f'struct H$ {{ n: {b}; }} {head} {{ _ = H${{ n = x }}; }}', error)
        yield Case(key + '/array', f'{head} {{ _ = [1]{b}{{ x }}; }}', error)
        yield Case(key + '/tuple', f'{head} {{ let z: ({b}, bool) = (x, true); }}', error)
        yield Case(key + '/generic', f'fn take$[T](y: T) {{}} {head} {{ take$[{b}](x); }}', error)
        yield Case(key + '/callback', f'{decl} fn use$(x: {a}, f: fn({b})) {{ f(x); }}', error)


def pairs(spec, full):
    enum = 'enum Code$: u8 { Zero = 0; One; }'
    types = {t: f for t, f in spec.scalar.items() if f not in ('never', 'void')}
    types['Code$'] = 'C-style enum'
    for a, b in product(types, repeat=2):
        x, y = types[a], types[b]
        src, dst = ['integer' if f in ('signed', 'unsigned') else f for f in (x, y)]
        decl = enum if 'Code$' in (a, b) else ''
        valid = a == b or (src, dst) in spec.casts
        yield Case(f'casts/{a}/{b}', f'{decl} fn cast$(x: {a}) {{ _ = x as {b}; }}',
                   '' if valid else 'invalid-conversion')
        yield from implicit(spec, full, a, b, decl, identity=a == b)
        if a == b:
            continue
        for (form, op), (domains, _) in spec.ops.items():
            if form != 'binary' or not full and op not in ('+', '<<', *spec.comparisons):
                continue
            allowed = set(domains)
            if op in ('==', '!='):
                allowed.add('C-style enum')
            error = 'operand-type-mismatch' if {x, y} <= allowed else INVALID
            if op in ('<<', '>>') and src == dst == 'integer':
                error = ''
            yield Case(f'mixed/{a}/{b}/{op}', f'{decl} fn mix$(x: {a}, y: {b}) {{ _ = x {op} y; }}', error)
            if op + '=' in spec.compound:
                yield Case(f'compound-mixed/{a}/{b}/{op}=',
                           f'{decl} fn mix$(x: mut {a}, y: {b}) {{ x {op}= y; }}', error)


def conversions(spec, full):
    yield from pairs(spec, full)
    yield from comparisons(spec)
    for ty, family in spec.scalar.items():
        if family in ('void', 'never'):
            continue
        yield from implicit(spec, full, ty, '?' + ty, wrap=True)
        yield from implicit(spec, full, '?' + ty, ty)
        yield from implicit(spec, full, ty, '? ?' + ty)
        peer = f'Peer_{ty}$'
        decl = f'type Tag$ = distinct {ty}; type {peer} = distinct {ty};'
        for a, b in [(ty, 'Tag$'), ('Tag$', ty), ('Tag$', peer), (peer, 'Tag$')]:
            yield from implicit(spec, full, a, b, decl)
            if ty not in (a, b):
                yield Case(f'casts/{a}/{b}', f'{decl} fn use$(x: {a}) {{ _ = x as {b}; }}',
                           'invalid-conversion')
            if family in ('signed', 'unsigned', 'float', 'char', 'bool'):
                for op in spec.comparisons:
                    if family in spec.ops['binary', op][0]:
                        yield Case(f'mixed/{a}/{b}/{op}', f'{decl} fn use$(x: {a}, y: {b}) '
                                   f'{{ _ = x {op} y; }}', 'operand-type-mismatch')
        alias = f'Alias_{ty}$'
        yield from implicit(spec, full, alias, ty, f'type {alias} = {ty};', identity=True)
    for a, b, decl in [
        ('A$', 'B$', 'struct A$ { n: i32; } struct B$ { n: i32; }'),
        ('U$', 'V$', 'enum U$ { A; B; } enum V$ { A; B; }'),
        ('Wrap$[i32]', 'Wrap$[u32]', 'struct Wrap$[T] { n: T; }'),
        ('[2]u8', '[3]u8', ''), ('(i32, bool)', '(i64, bool)', ''),
        ('complex[f32]', 'complex[f64]', ''), ('f32x2x2', 'f32x2x3', ''),
    ]:
        for x, y in [(a, b), (b, a)]:
            yield from implicit(spec, full, x, y, decl)
            # `as` requires a named target even for tuples and arrays.
            yield Case(f'casts/{x}/{y}', f'{decl} type Dest$ = {y}; '
                       f'fn use$(x: {x}) {{ _ = x as Dest$; }}', 'invalid-conversion')
    # Same lane count is necessary, but an explicit lane conversion must
    # also exist. Use the scalar cast table, not a second vector whitelist.
    for a, b in product(spec.elements['vec'], repeat=2):
        src, dst = ['integer' if spec.scalar[t] in ('signed', 'unsigned') else spec.scalar[t]
                    for t in (a, b)]
        x = f'vec[{a}, 2]'
        for n in (2, 3):
            y = f'vec[{b}, {n}]'
            valid = n == 2 and (a == b or (src, dst) in spec.casts)
            yield Case(f'casts/{x}/{y}', f'fn use$(x: {x}) {{ _ = x as {y}; }}',
                       '' if valid else 'invalid-conversion')
            yield from implicit(spec, full, x, y, identity=x == y)
