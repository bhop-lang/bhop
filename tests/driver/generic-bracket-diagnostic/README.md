# Generic bracket diagnostics

Run from the repository root:

```sh
python3 tests/driver/generic-bracket-diagnostic/check_messages.py bootstrap/build/bhopc
```

These independent parser UX checks cover mistaken angle brackets in field
and parameter types, including nested type arguments. They preserve the
primary syntax-error location while checking for a square-bracket hint.
Controls cover comparisons, comparisons after casts, constant type arguments,
and unrelated missing delimiters.

The fixtures are parsed only. Message wording checks are separate from the
conformance contract, which leaves explanatory prose free.
