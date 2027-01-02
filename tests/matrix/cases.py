"""Finite products of spec domains. Each row is independently reproducible."""

from dataclasses import dataclass
from itertools import product

from spec import require


@dataclass(frozen=True)
class Case:
    name: str
    source: str                 # $ is a per-file unique suffix
    error: str = ''             # one diagnostic on this line, or acceptance
    runtime: str = ''           # optional boolean expression to execute
    imported: str = ''          # optional declaration in another module

    @property
    def kind(self):
        return 'runtime' if self.runtime else 'reject' if self.error else 'accept'


# Representatives of open-ended type families, not additional built-in names.
# The last column names the operator family (or no same-type operators).
USER = [
    ('Record$', 'struct Record$ { n: i32; }', ''),
    ('Wrap$[i32]', 'struct Wrap$[T] { v: T; }', ''),
    ('Nested$', 'struct Part$ { n: i32; } struct Nested$ { p: Part$; }', ''),
    ('Flag$', 'enum Flag$ { A; B; }', 'unit'),
    ('Code$', 'enum Code$: u8 { A = 0; B; }', 'unit'),
    ('Event$', 'enum Event$ { A; B { n: i32; } }', ''),
    ('Deep$', 'type Base$ = distinct i32; type Deep$ = distinct Base$;', ''),
    ('Key$', 'struct Key$ { n: i32; } pure fn Key$.eq(self, other: Key$) bool { return self.n == other.n; }', ''),
    ('Owner$', 'struct Owner$ { xs: List[i32]; }', ''),
    ('Label$', 'struct Label$ { s: str; }', ''),
    ('[2]u8', '', ''), ('(i32, bool)', '', ''), ('?i32', '', 'unit'),
    ('List[i32]', '', ''), ('Map[i32, i32]', '', ''), ('Box[i32]', '', ''),
    ('shared i32', '', ''), ('shared fn(i32) i32', '', ''),
]
PARAM = {'[]T': '[]i32', '[]mut T': '[]mut i32', '[rank N]T': '[rank 2]i32',
         '[rank N]mut T': '[rank 2]mut i32', 'dyn I': 'dyn Format',
         'fn(A, B) R': 'fn(i32, bool) i32', 'do(A, B)': 'do(i32, bool)', 'Scope': 'Scope'}
INVALID = 'invalid-operand-type'


def representatives(spec, full):
    for ty, family in spec.types.items():
        if ty in spec.shapes:
            ctor, _, dims = spec.shapes[ty]
            if not full and dims and any(n != spec.dimensions[ctor][0].start for n in dims):
                continue
        yield ty, family


def operators(spec, label, ty, family, decl='', dims=(), generic=''):
    for (form, op), (domains, result) in spec.ops.items():
        if generic:
            # Generic operators must work for every admitted type (8.4–5).
            valid = set(spec.bounds[generic]) <= set(domains)
        elif family == 'unit':
            valid = op in ('==', '!=')
        else:
            valid = family in domains
        error = '' if valid else INVALID
        if family == 'mat' and op == '*' and dims[0] != dims[1]:
            error = 'matrix-dimension-mismatch'
        expr = f'{op}x' if form == 'prefix' else f'x {op} y'
        target = ty if result == 'same' else 'bool'
        if valid and result == 'mask':
            target = f'vec[bool, {dims[0]}]'
        bind = '_' if error else f'let z: {target}'
        bound = 'Sub$' if generic and decl else generic
        params = f'[T: {bound}]' if bound else ''
        source = f'{decl} fn op${params}(x: {ty}, y: {ty}) {{ {bind} = {expr}; }}'
        yield Case(f'operators/{label}/{form}/{op}', source, error)
        if form == 'binary' and op + '=' in spec.compound:
            yield Case(f'compound/{label}/{op}=',
                       f'{decl} fn update${params}(x: mut {ty}, y: {ty}) {{ x {op}= y; }}', error)


def parameters(spec, label, ty, decl='', full=False):
    for mode, (prefix, marker) in spec.modes.items():
        param = prefix + ty
        # A move parameter is a movable place. Explicit transfer works for
        # all kinds and is mandatory for owned values (7.2).
        arg = marker + 'x'
        key = f'parameters/{label}/{mode}'
        fn = f'{decl} fn take$(x: {param}) {{}}'
        yield Case(key + '/direct', f'{fn} fn use$(x: {param}) {{ take$({arg}); }}')
        yield Case(key + '/callback',
                   f'{decl} fn use$(x: {param}, f: fn({param})) {{ f({arg}); }}')
        if mode == 'mut':
            yield Case(key + '/missing', f'{fn} fn use$(x: mut {ty}) {{ take$(x); }}', 'missing-mut-marker')
            yield Case(key + '/immutable', f'{fn} fn use$(x: {ty}) {{ take$(mut x); }}', 'mut-of-immutable')
        else:
            yield Case(key + '/unexpected', f'{fn} fn use$(x: mut {ty}) {{ take$(mut x); }}',
                       'unexpected-mut-marker')
        if full:
            for call, suffix in [('inferred', ''), ('explicit', f'[{ty}]')]:
                yield Case(f'{key}/{call}', f'{decl} fn take$[T](x: {prefix}T) {{}} '
                           f'fn use$(x: {param}) {{ take${suffix}({arg}); }}')
            yield Case(key + '/method', f'{decl} struct Host$ {{ n: i32; }} '
                       f'fn Host$.take(self, x: {param}) {{}} '
                       f'fn use$(h: Host$, x: {param}) {{ h.take({arg}); }}')


def parameter_only(spec):
    require(PARAM.keys() == spec.parameters.keys(), 'parameter-only forms and fixtures differ')
    for form, ty in PARAM.items():
        allowed, read_mut = spec.parameters[form]
        for mode, (prefix, marker) in spec.modes.items():
            key = f'parameter-only/{ty}/{mode}'
            fn = f'fn take$(x: {prefix}{ty}) {{}}'
            if mode not in allowed:
                yield Case(key, fn, 'parameter-only-type')
                continue
            if mode == 'read' and read_mut:
                marker = 'mut '
            # A forwarded block, unlike a literal block, is an ordinary argument.
            args = f'({marker}x)'
            yield Case(key, f'{fn} fn use$(x: {prefix}{ty}) {{ take${args}; }}')
            if marker:
                yield Case(key + '/missing', f'{fn} fn use$(x: {prefix}{ty}) {{ take$(x); }}',
                           'missing-mut-marker')


def shapes(spec):
    for alias, ty in spec.aliases.items():
        yield Case(f'aliases/{alias}', f'fn a$(x: {ty}) {alias} {{ return x; }} '
                   f'fn b$(x: {alias}) {ty} {{ return x; }}')
    for ctor, elements in spec.elements.items():
        axes = spec.dimensions[ctor]
        for lane in spec.scalar:
            # Vary one dimension across each boundary independently.
            for dims in product(*[(r.start - 1, r.start, r.stop - 1, r.stop) for r in axes]):
                args = ', '.join([lane, *map(str, dims)])
                ty = f'{ctor}[{args}]'
                valid = lane in elements and all(n in r for n, r in zip(dims, axes))
                yield Case('shapes/' + ty, f'fn use$(x: {ty}) {{}}',
                           '' if valid else 'invalid-builtin-type-argument')


def products(spec):
    # Matrix dimensions are independent. Check the actual result shape,
    # not just whether a product type-checks (3.3).
    for ty, (ctor, lane, dims) in spec.shapes.items():
        if ctor != 'mat':
            continue
        rows, cols = dims
        for k in spec.dimensions[ctor][0]:
            error = '' if k == cols else 'matrix-dimension-mismatch'
            rhs = f'vec[{lane}, {k}]'
            lhs = '_' if error else f'let z: vec[{lane}, {rows}]'
            yield Case(f'products/{ty}/{rhs}', f'fn prod$(x: {ty}, y: {rhs}) {{ {lhs} = x * y; }}', error)
            for n in spec.dimensions[ctor][1]:
                rhs = f'mat[{lane}, {k}, {n}]'
                lhs = '_' if error else f'let z: mat[{lane}, {rows}, {n}]'
                yield Case(f'products/{ty}/{rhs}', f'fn prod$(x: {ty}, y: {rhs}) {{ {lhs} = x * y; }}', error)


def methods(spec):
    for method, (arg, result) in spec.integer_methods.items():
        for ty in spec.families['signed'] + spec.families['unsigned'] + ['T']:
            param = '[T: Integer]' if ty == 'T' else ''
            target = ty if result == 'T' else result
            call = f'x.{method}({"n" if arg else ""})'
            args = f', n: {arg}' if arg else ''
            yield Case(f'methods/{ty}/{method}', f'fn use${param}(x: {ty}{args}) {target} {{ return {call}; }}')
            if not param:
                yield Case(f'methods/distinct-{ty}/{method}', f'type Tag$ = distinct {ty}; '
                           f'fn use$(x: Tag${args}) {{ _ = {call}; }}', 'unknown-member')


def checks(spec, full):
    yield from methods(spec)
    yield from products(spec)
    yield from shapes(spec)
    for ty in spec.c_aliases:
        yield from parameters(spec, ty, ty, full=full)
    for ty in ('*i32', '*const u8', '?*c_void', 'extern fn(i32) i32'):
        yield from parameters(spec, ty, ty, full=full)
    yield from parameter_only(spec)
    for ty, family in representatives(spec, full):
        dims = spec.shapes[ty][2] if ty in spec.shapes else ()
        yield from operators(spec, ty, ty, family, dims=dims)
        yield from parameters(spec, ty, ty, full=full)
        if family not in ('signed', 'unsigned', 'float', 'char', 'bool', 'str'):
            continue
        for kind in ('alias', 'distinct'):
            prefix = 'distinct ' if kind == 'distinct' else ''
            decl = f'type Tag$ = {prefix}{ty};'
            label = f'{kind}-{ty}'
            domain = '' if prefix and family == 'str' else family
            yield from operators(spec, label, 'Tag$', domain, decl)
            yield from parameters(spec, label, 'Tag$', decl, full)
            yield Case(f'casts/{label}/roundtrip', f'{decl} fn conv$(x: {ty}) {ty} '
                       f'{{ return (x as Tag$) as {ty}; }}')
    for ty in spec.families['signed'] + spec.families['unsigned'] + spec.families['float']:
        yield Case(f'packs/{ty}', f'fn sink$(args: ..dyn Format) {{}} '
                   f'fn use$(x: {ty}) {{ sink$(x, x); }}')
    for ty, decl, domain in USER:
        yield from operators(spec, ty, ty, domain, decl)
        yield from parameters(spec, ty, ty, decl, full)
    for bound in spec.bounds:
        yield from operators(spec, bound, 'T', '', generic=bound)
        yield from operators(spec, 'inherited-' + bound, 'T', '', f'interface Sub$: {bound} {{}}',
                             generic=bound)
