"""Exact-boundary and single-rounding probes, independent of both compilers."""

import math
import struct
from fractions import Fraction

from oracle import arith
from cases import Case
from spec import require


def fit(types, text, floating):
    value = Fraction(text)
    if floating and all(t in arith.INT for t in types):
        return 'float-constant-to-integer'
    for t in types:
        if t in arith.INT:
            ok = not floating and arith.INT[t].fits(value)
        else:
            rounded = arith.round_to_float(value, arith.FLOAT[t])
            ok = math.isfinite(rounded) and (floating or value == rounded)
        if not ok:
            return 'constant-does-not-fit'
    return ''


def origins(text):
    yield 'literal', text, '', ''
    yield 'named', 'N$', f'const N$ = {text};', ''
    yield 'imported', 'values.N$', '', f'pub const N$ = {text};'
    yield 'computed', f'(({text}) + 1 - 1)', '', ''


def contexts(ty, bound, expr):
    generic = f'[T: {bound}]' if bound else ''
    header = f'fn use${generic}(x: {ty})'
    yield 'let', f'{header} {{ let a: {ty} = {expr}; }}'
    yield 'return', f'{header} {ty} {{ return {expr}; }}'
    yield 'assign', f'{header} {{ var a = x; a = {expr}; }}'
    yield 'compound', f'{header} {{ var a = x; a += {expr}; }}'
    yield 'left', f'{header} {{ _ = {expr} == x; }}'
    yield 'right', f'{header} {{ _ = x + {expr}; }}'
    yield 'array', f'{header} {{ _ = [1]{ty}{{ {expr} }}; }}'
    yield 'optional', f'{header} ?{ty} {{ return {expr}; }}'
    for mode in ('read', 'move'):
        prefix = 'move ' if mode == 'move' else ''
        args = f'[{ty}]' if bound else ''
        yield mode, (f'fn pass${generic}(a: {prefix}{ty}) {{}} '
                     f'{header} {{ pass${args}({expr}); }}')
    if bound:
        pair = f'fn pair$[U: {bound}](a: U, b: U) {{}}'
        yield 'infer-first', f'{pair} {header} {{ pair$({expr}, x); }}'
        yield 'infer-last', f'{pair} {header} {{ pair$(x, {expr}); }}'


def boundaries(spec, full):
    for bound, families in spec.bounds.items():
        # A complex constant is checked against its real component type.
        types = {t for t, f in spec.scalar.items() if f in families}
        if 'complex' in families:
            types.update(spec.elements['complex'])
        for text in ('127', '128', '-1', '257', '0.5', '65519.99999999999999', '65520.0'):
            error = fit(types, text, '.' in text)
            for origin, expr, decl, imported in origins(text):
                for context, source in contexts('T', bound, expr):
                    yield Case(f'bounds/{bound}/{text}/{origin}/{context}', (decl + ' ' + source).strip(),
                               error, imported=imported)
    for ty in spec.scalar:
        if ty in arith.INT:
            t = arith.INT[ty]
            values = [str(n) for n in (t.min - 1, t.min, t.max, t.max + 1)] + ['1.0']
        elif ty in arith.FLOAT:
            t = arith.FLOAT[ty]
            # Adjacent integers around the first inexact one, plus the
            # midpoint between the maximum finite number and overflow.
            midpoint = int(t.max + 2 ** (t.emax - t.mant))
            values = [str(1 << t.mant), str((1 << t.mant) + 1), f'{midpoint - 1}.0', f'{midpoint}.0']
        else:
            continue
        for text in values:
            error = fit([ty], text, '.' in text)
            for origin, expr, decl, imported in origins(text):
                for context, source in contexts(ty, '', expr):
                    if full or context in ('let', 'return'):
                        yield Case(f'constants/{ty}/{text}/{origin}/{context}', (decl + ' ' + source).strip(),
                                   error, imported=imported)


def bits(ty, value):
    rounded = arith.round_to_float(value, arith.FLOAT[ty])
    raw = struct.pack('>' + {'f16': 'e', 'bf16': 'f', 'f32': 'f', 'f64': 'd'}[ty], rounded)
    if ty == 'bf16':
        raw = raw[:2]
    return len(raw) * 8, int.from_bytes(raw, 'big')


def runtime(spec):
    floats = spec.families['float']
    for target in floats:
        precision = arith.FLOAT[target].mant
        # Midpoint and a rational just above it. Decimal expansion uses
        # integers only; in particular this never goes through host double.
        for side in (0, 1):
            n = precision + 60
            v = Fraction(1) + Fraction(1, 2 ** precision) + Fraction(side, 2 ** n)
            digits = str(v.numerator * 10 ** n // v.denominator)
            text = digits[:-n] + '.' + digits[-n:]
            for origin, expr, decl, imported in origins(text):
                # One declaration, several instantiations in the same file.
                fn = f'{decl} @noinline fn val$[T: Float]() T {{ return {expr}; }}'
                tests = []
                for ty in floats:
                    width, expected = bits(ty, v)
                    tests.append(f'unsafe {{ bitcast[u{width}](val$[{ty}]()) }} == {expected}')
                yield Case(f'rounding/{target}/{side}/{origin}', fn, runtime=' && '.join(tests),
                           imported=imported)
    for ty in spec.families['signed'] + spec.families['unsigned'] + floats:
        bound = 'Integer' if ty in arith.INT else 'Float'
        for mode, (prefix, marker) in spec.modes.items():
            # Ensure the destination of a mut argument is actually updated,
            # and that a parameter survives an out-of-line ABI round trip.
            arg = marker + 'x'
            body = 'x = x + 1; return x;' if mode == 'mut' else 'return x + 1;'
            fn = f'@noinline fn inc$[T: {bound}](x: {prefix}T) T {{ {body} }}'
            post = ' && x == 42' if mode == 'mut' else ''
            fn += f' fn ok$() bool {{ var x: {ty} = 41; return inc$[{ty}]({arg}) == 42{post}; }}'
            yield Case(f'passing/{ty}/{mode}', fn, runtime='ok$()')


def exact_cases(spec, full):
    require(set(spec.families['signed'] + spec.families['unsigned']) == arith.INT.keys(),
            'integer inventory and oracle differ')
    require(set(spec.families['float']) == arith.FLOAT.keys(), 'float inventory and oracle differ')
    yield from boundaries(spec, full)
    yield from runtime(spec)
