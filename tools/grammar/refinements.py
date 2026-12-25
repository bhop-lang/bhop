#!/usr/bin/env python3
"""Experimental Appendix A overlay. No compiler or normative grammar changes."""
import check


def main():
    src = '\n'.join(check.code_blocks(check.GRAMMAR, 'ebnf'))
    old = '"distinct" type ";"'
    if src.count(old) != 1:
        raise SystemExit('Appendix A changed: review the overlay')
    reserved, contextual = check.keywords()
    if 'where' in reserved:
        raise SystemExit('where must remain an identifier')
    # Like check.py, collapse the contextual spelling to IDENT. The real parser
    # must additionally check the spelling at this single declaration site.
    def build(delta):
        reader = check.EbnfParser(check.tokenize_ebnf(src.replace(old, delta)),
                                  as_ident=contextual | {'where'})
        rules, order = reader.rules()
        return check.Table(check.Grammar(rules, order), 'module')

    broad = build('"distinct" type ( "where" "(" expr ")" )? ";"')
    _, rejected = broad.actions()
    print(f'General type suffix: {len(rejected)} conflicting actions')
    t = build(old + ' | "type" IDENT "=" "distinct" IDENT "where" "(" expr ")" ";"')
    table, conflicts = t.actions()
    if conflicts:
        raise SystemExit(f'LALR conflicts: {conflicts[:5]}')
    check.goto = [{s: d for s, d in row.items() if s in t.nts} for row in t.trans]
    for src in ('type Port = distinct u16 where (self > 0);',
                'type Percent = distinct u8 where (self >= 0 && self <= 100);',
                'type where = distinct i32;', 'fn where(x: Port) Port { return x; }'):
        check.parse(src, table, t.prods, reserved)
    for src in ('type Bad = u16 where (self > 0);',
                'type Bad = distinct u16 where ();',
                'type Bad = distinct u16 where self > 0;',
                'fn f(x: u8 where (self > 0)) {}'):
        try:
            check.parse(src, table, t.prods, reserved)
        except SyntaxError:
            continue
        raise SystemExit(f'unexpectedly parsed: {src}')
    examples = list(check.spec_examples())
    for name, block in examples:
        err = check.try_parse(block, table, t.prods, reserved)
        if err:
            raise SystemExit(f'{name}: {err}')
    print(f'{len(t.states)} LALR(1) states, no conflicts; 8 probes and {len(examples)} examples pass')


if __name__ == '__main__':
    main()
