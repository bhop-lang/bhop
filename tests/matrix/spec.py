"""Read the marked, human-readable spec tables. No compiler dependencies."""

import re
from itertools import product
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = {
    'numeric-comparisons': 'Floating-point operand|Integer operand|Outcome|Example',
    'primitives': 'Family|Types|Description',
    'integer-methods': 'Method|Result',
    'c-aliases': 'C|BunnyHopper alias|LP64 type',
    'strings': 'Family|Types|Description',
    'constructors': 'Constructor|Elements|Dimensions|Alias sizes or names',
    'parameter-only': 'Type|Modes|Argument marker for read|Description',
    'modes': 'Mode|Syntax|Meaning|At the call site',
    'operators': 'Form|Operators|Operand families|Result',
    'casts': 'From|To|Behavior',
    'bounds': 'Bound|Admitted families|Fit rule',
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def cells(line, where):
    require(line.startswith('|') and line.endswith('|'), f'{where}: expected table row')
    fields = [s.strip().replace(r'\|', '|') for s in re.split(r'(?<!\\)\|', line[1:-1])]
    require(all(fields), f'{where}: empty cell')
    return fields


def tables(directory):
    result = {}
    for path in sorted(directory.glob('*.md')):
        name = None
        for number, line in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
            where = f'{path.name}:{number}'
            mark = re.fullmatch(r'<!-- matrix:([a-z-]+) -->', line)
            if mark:
                require(name is None, f'{where}: nested matrix')
                name = mark[1]
                require(name in SCHEMA and name not in result, f'{where}: unknown or duplicate {name}')
                header = SCHEMA[name].split('|')
                rows = []
            elif line == '<!-- /matrix -->':
                require(name and len(rows) > 2, f'{where}: unexpected end or empty table')
                result[name] = rows[2:]
                name = None
            elif name:
                row = cells(line, where)
                require(len(row) == len(header), f'{where}: wrong column count in {name}')
                if not rows:
                    require(row == header, f'{where}: expected {header}')
                elif len(rows) == 1:
                    require(all(re.fullmatch(':?-{3,}:?', c) for c in row), f'{where}: bad separator')
                rows.append(row)
        require(name is None, f'{path}: unterminated {name}')
    require(result.keys() == SCHEMA.keys(), f'missing tables: {SCHEMA.keys() - result.keys()}')
    return result


def code(text):
    require(re.fullmatch('`[^`]+`', text), f'expected a single code span: {text}')
    return text[1:-1]


def words(text, allowed=None):
    items = text.split()
    require(items and len(items) == len(set(items)), f'empty or repeated items: {text}')
    if allowed is not None:
        require(set(items) <= set(allowed), f'unknown entries: {set(items) - set(allowed)}')
    return items


def put(mapping, key, value):
    require(key not in mapping, f'duplicate matrix key: {key}')
    mapping[key] = value


def tokens(grammar, *rules):
    result = set()
    for rule in rules:
        matches = re.findall(r'^' + rule + r'\s*=([^;]+);', grammar, re.M)
        require(len(matches) == 1, f'expected one grammar rule for {rule}')
        result.update(re.findall(r'"([^"]+)"', matches[0]))
    return result


class Spec:
    def __init__(self, directory=ROOT / 'spec'):
        data = tables(directory)
        grammar = (directory / 'A-grammar.md').read_text(encoding='utf-8')
        self.scalar = {}
        self.families = {}
        for family, names, _ in data['primitives'] + data['strings']:
            put(self.families, family, words(code(names)))
            for name in self.families[family]:
                require(re.fullmatch('[a-z][a-z0-9_]*', name), f'invalid type name: {name}')
                put(self.scalar, name, family)
        require(set(self.families) == set('signed unsigned float char bool str cstr void never'.split()),
                'missing family or family without a fixture')
        self.integer_methods = {}
        for signature, _ in data['integer-methods']:
            match = re.fullmatch(r'x\.(\w+)\((?:n: (u32))?\) (T|u32)', code(signature))
            require(match, f'unsupported method signature: {signature}')
            put(self.integer_methods, match[1], (match[2], match[3]))
        self.c_aliases = {}
        for names, aliases, _ in data['c-aliases']:
            # Never assume LP64 widths on other targets.
            names, aliases = names.split(', '), aliases.split(', ')
            require(len(aliases) == len(names), f'wrong number of C aliases: {aliases}')
            for name, alias in zip(names, aliases):
                put(self.c_aliases, code(alias), code(name))
        self.shapes = {}
        self.aliases = {}
        self.elements = {}
        self.dimensions = {}
        expected = {'vec': 'N', 'mat': 'RC', 'complex': ''}
        for ctor, elements, dimensions, aliases in data['constructors']:
            ctor = code(ctor)
            require(ctor in expected, f'no fixture for {ctor}')
            lanes = words(elements, self.families)
            put(self.elements, ctor, [t for t, f in self.scalar.items() if f in lanes])
            axes = {}
            for axis in ([] if dimensions == 'none' else words(code(dimensions))):
                match = re.fullmatch(r'([A-Z])=(\d+)\.\.(\d+)', axis)
                require(match and 1 <= int(match[2]) <= int(match[3]), f'bad dimension: {axis}')
                put(axes, match[1], range(int(match[2]), int(match[3]) + 1))
            require(''.join(axes) == expected[ctor], f'wrong dimensions: {ctor}')
            self.dimensions[ctor] = list(axes.values())
            if ctor == 'vec':
                sizes = list(map(int, words(code(aliases))))
                require(set(sizes) <= set(axes['N']), 'vector alias outside lane range')
            elif ctor == 'mat':
                require(aliases == 'all', 'unknown matrix alias rule')
            else:
                named = {}
                for pair in words(code(aliases)):
                    lane, alias = pair.split('=')
                    require(lane in self.elements[ctor], f'unknown complex element: {lane}')
                    put(named, lane, alias)
            for lane in self.elements[ctor]:
                for dims in product(*axes.values()):
                    ty = f'{ctor}[{", ".join([lane, *map(str, dims)])}]'
                    put(self.shapes, ty, (ctor, lane, dims))
                    if ctor == 'complex':
                        if lane in named:
                            put(self.aliases, named[lane], ty)
                    elif ctor == 'mat' or (self.scalar[lane] != 'bool' and dims[0] in sizes):
                        put(self.aliases, 'x'.join([lane, *map(str, dims)]), ty)
        require(self.elements.keys() == expected.keys(), 'missing numeric constructor')
        require(not self.aliases.keys() & self.scalar.keys(), 'alias shadows a scalar')
        self.types = dict(self.scalar)
        for ty, (ctor, lane, _) in self.shapes.items():
            self.types[ty] = 'vec.' + self.scalar[lane] if ctor == 'vec' else ctor
        families = set(self.types.values())
        self.ops = {}
        for form, ops, domains, result in data['operators']:
            require(form in ('binary', 'prefix') and result in ('same', 'mask', 'bool'), 'bad operator row')
            for op in words(code(ops)):
                put(self.ops, (form, op), (words(domains, families), result))
        binary = tokens(grammar, 'bit_or', 'bit_xor', 'bit_and', 'shift', 'additive',
                        'multiplicative', 'and_expr', 'or_expr', 'compare_op')
        unary = tokens(grammar, 'unary') - {'*', 'move', '&', 'mut', 'spawn', '('}
        for form, ops in [('binary', binary), ('prefix', unary)]:
            diff = ops ^ {op for kind, op in self.ops if kind == form}
            require(not diff, f'{form} operator table and grammar differ: {sorted(diff)}')
        self.comparisons = sorted(op for op in tokens(grammar, 'compare_op')
                                  if 'float' in self.ops['binary', op][0])
        require(len(self.comparisons) == 6, 'expected six numeric comparisons')
        self.numeric_comparisons = {}
        for left, right, outcome, _ in data['numeric-comparisons']:
            error = '' if outcome == 'valid' else code(outcome)
            require(error in ('', 'operand-type-mismatch', 'float-constant-to-integer'),
                    f'bad comparison outcome: {outcome}')
            put(self.numeric_comparisons, (left, right), error)
        require(self.numeric_comparisons.keys() == set(product(('typed', 'untyped'), repeat=2)),
                'expected all four typed/untyped numeric comparison rules')
        self.compound = tokens(grammar, 'assign_op') - {'='}
        require(self.compound <= {op + '=' for op in binary}, 'unmapped compound assignment')
        self.casts = {}
        for src, dst, behavior in data['casts']:
            pair = src.strip('`'), dst.strip('`')
            if pair != ('T', 'distinct T'):
                require(set(pair) <= {'integer', 'float', 'char', 'bool', 'C-style enum'}, f'bad cast: {pair}')
            put(self.casts, pair, behavior)
        require(('T', 'distinct T') in self.casts, 'missing distinct conversion rule')
        self.bounds = {}
        for bound, domains, _ in data['bounds']:
            put(self.bounds, code(bound), words(domains, families))
        require(set(self.bounds) == {'Integer', 'Float', 'Number'}, 'missing or unhandled numeric bound')
        self.modes = {}
        for mode, syntax, _, call in data['modes']:
            require(mode in ('read', 'mut', 'move'), f'unknown mode: {mode}')
            signature = re.fullmatch(r'x: (mut |move )?T', code(syntax))
            marker = re.match(r'`f\((mut |move )?v\)`', call)
            require(signature and marker and signature[1] == marker[1] and
                    (signature[1] or 'read').strip() == mode, f'bad parameter syntax: {mode}')
            put(self.modes, mode, (signature[1] or '', marker[1] or ''))
        require(set(self.modes) == {'read', 'mut', 'move'}, 'missing parameter mode')
        self.parameters = {}
        for name, modes, marker, _ in data['parameter-only']:
            require(marker in ('none', '`mut`'), f'unknown marker: {marker}')
            put(self.parameters, code(name), (words(modes, self.modes), marker == '`mut`'))
