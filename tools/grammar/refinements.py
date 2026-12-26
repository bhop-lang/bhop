#!/usr/bin/env python3
"""Experimental Appendix A overlay for refinement types.

`where` stays contextual (not a reserved keyword) by attaching only to
non-function types (`type_prefix* base_type`), avoiding the 15 LALR(1)
conflicts with optional `fn()` return types. `edit(mut x) do (mut d) { ... }`
and `try_edit(mut x) do (mut d) { ... }` reuse BunnyHopper's existing call +
`do` block syntax with no grammar additions.
"""
import check


def main():
    src = '\n'.join(check.code_blocks(check.GRAMMAR, 'ebnf'))
    patches = [
        ('"distinct" type ";"',
         '"distinct" type ";"\n'
         '                | "type" IDENT generic_params? "=" "distinct"? type_prefix* base_type "where" "(" expr ")" ";"'),
        ('| IDENT ":" mode? type',
         '| IDENT ":" mode? type\n'
         '                | IDENT ":" mode? type_prefix* base_type "where" "(" expr ")"'),
    ]
    for old, new in patches:
        if src.count(old) != 1:
            raise SystemExit(f'Appendix A changed: review overlay anchor {old!r}')
        src = src.replace(old, new, 1)

    reserved, contextual = check.keywords()
    if 'where' in reserved or 'edit' in reserved:
        raise SystemExit('where and edit must remain identifiers')

    reader = check.EbnfParser(check.tokenize_ebnf(src), as_ident=contextual | {'where'})
    rules, order = reader.rules()
    t = check.Table(check.Grammar(rules, order), 'module')
    table, conflicts = t.actions()
    if conflicts:
        raise SystemExit(f'LALR conflicts: {conflicts[:5]}')

    check.goto = [{s: d for s, d in row.items() if s in t.nts} for row in t.trans]
    valid_probes = (
        'type Port = distinct u16 where (self > 0);',
        'type Percent = u8 where (self >= 0 && self <= 100);',
        'type NonEmpty[T] = []T where (self.len() > 0);',
        'type Ordered = distinct Interval where (self.lo <= self.hi);',
        'type where = distinct i32;',
        'fn where(x: Port) Port { return x; }',
        'fn edit(n: mut i32) { n += 1; }',
        'fn get(xs: []u8 where (self.len() > 0), i: usize where (self < xs.len())) u8 { return xs[i]; }',
        'fn bump(x: mut Port) { edit(mut x) do (mut d) { d += 1; }; }',
        'fn try_bump(x: mut Port) bool { return try_edit(mut x) do (mut d) { d += 1; }; }',
    )
    for prog in valid_probes:
        check.parse(prog, table, t.prods, reserved)

    invalid_probes = (
        'type Bad = distinct u16 where ();',
        'type Bad = distinct u16 where self > 0;',
        'fn f(x: mut Port) { edit (mut x) |d| { d += 1; } }',
    )
    for prog in invalid_probes:
        try:
            check.parse(prog, table, t.prods, reserved)
        except SyntaxError:
            continue
        raise SystemExit(f'unexpectedly parsed: {prog}')

    examples = list(check.spec_examples())
    for name, block in examples:
        err = check.try_parse(block, table, t.prods, reserved)
        if err:
            raise SystemExit(f'{name}: {err}')
    print(f'{len(t.states)} LALR(1) states, no conflicts; '
          f'{len(valid_probes) + len(invalid_probes)} probes and {len(examples)} examples pass')


if __name__ == '__main__':
    main()
