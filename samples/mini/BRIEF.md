# mini

An interpreter for a small functional language: a lexer, a parser that
builds a syntax tree, a type checker that reports every error with its
position, and a tree-walking evaluator. It shows the shape of a compiler
front end at a realistic size: recursive enums, ownership of trees,
passes over them, and diagnostics.

## Usage

```
mini <file>
```

- With no argument or more than one, it writes `usage: mini <file>` and
  a line feed to standard error and exits with status 2.
- When the file can't be read, or is not UTF-8, it writes
  `mini: `, the error and a line feed to standard error, and exits with
  status 1. The error's text is whatever the error prints, which names
  the path.
- Otherwise it lexes, parses and checks the whole file, then runs it.
  `print` writes to standard output. Diagnostics go to standard error as
  `<file>:<line>:<column>: error: <message>`, or `runtime error:` in
  place of `error:` for errors while running, where `<file>` is the path
  as given. Any diagnostic makes the exit status 1; otherwise it is 0.

Lines and columns count from 1. A column counts bytes.

## The language

```
# A comment runs to the end of the line.
fn fact(n: int) int = if n <= 1 then 1 else n * fact(n - 1);
let x = fact(5);
print x;
print x > 100 and not (x == 0);
```

### Lexing

Spaces, tabs, carriage returns and line feeds separate tokens. The tokens
are:

- integers: one or more digits `0`-`9`, at most 9223372036854775807
  (`integer too large` otherwise, at the literal);
- names: a letter `a`-`z` or `A`-`Z` or `_`, then letters, digits and `_`;
- keywords, which are not names: `fn let print if then else and or not
  true false int bool`;
- `( ) , : ; = + - * / % < <= > >= == !=`.

Any other character is `unexpected character '<c>'`, with the character
as it is. A lexing error stops everything; it is the only diagnostic.

### Grammar

```
program = { item } ;
item    = "fn" NAME "(" [ param { "," param } ] ")" type "=" expr ";"
        | "let" NAME "=" expr ";"
        | "print" expr ";" ;
param   = NAME ":" type ;
type    = "int" | "bool" ;
expr    = "if" expr "then" expr "else" expr | or ;
or      = and { "or" and } ;
and     = cmp { "and" cmp } ;
cmp     = add [ ( "<" | "<=" | ">" | ">=" | "==" | "!=" ) add ] ;
add     = mul { ( "+" | "-" ) mul } ;
mul     = unary { ( "*" | "/" | "%" ) unary } ;
unary   = ( "-" | "not" ) unary | primary ;
primary = INT | "true" | "false" | NAME | NAME "(" [ expr { "," expr } ] ")"
        | "(" expr ")" ;
```

Binary operators group to the left, except comparisons, which do not
chain: `1 < 2 < 3` is a syntax error. An `if` is only a whole expression,
so `1 + if ...` needs parentheses.

The first token at which the input stops being the start of a valid
program is a syntax error: `syntax error at '<token>'`, with the token's
text, at the token, or `syntax error at end of input`, at the position
after the file's last character (line 3, column 1 for a file of two lines
that ends with a line feed). Parsing stops at the first syntax error; it is the only
diagnostic.

### Names

- Every function can be called from anywhere in the file, before or
  after its definition and from itself.
- In a function's body the names are its parameters, then the
  functions. A body cannot see `let`s.
- In a `let` or a `print`, the names are the `let`s that come before it,
  then the functions.
- A second function, parameter of one function, or `let` with a name
  already taken is `duplicate definition of '<name>'`, at its name. A
  `let` named like a function is one too. A parameter may share a
  function's name, and hides it in the body. The first definition is the
  one that counts, and a duplicate function's body is still checked.

### Types

The types are `int`, a signed 64-bit integer, and `bool`.

- `+ - * / %` and unary `-` take `int` operands and give an `int`.
  `< <= > >=` take `int`s and give a `bool`. `== !=` take two operands of
  the same type and give a `bool`: the right operand must have the left
  operand's type. `and`, `or` and `not` take and give `bool`s.
- An `if` needs a `bool` condition. The `else` branch must have the
  `then` branch's type, which is the `if`'s type.
- An argument must have its parameter's type, and a function's body its
  return type.

The messages are:

| Error | Message | Position |
|---|---|---|
| an expression of the wrong type | `expected <type>, found <type>` | the start of that expression |
| a name that is not defined | `unknown name '<name>'` | the name |
| a function used as a value | `'<name>' is a function, not a value` | the name |
| a call of a parameter or `let` | `'<name>' is not a function` | the name |
| a call with too few or too many arguments | `wrong number of arguments to '<name>': expected <n>, found <n>` | the function's name |
| a duplicate | `duplicate definition of '<name>'` | the name |

The start of an expression is its first token: the operand on the left
of a binary operator, the `(` of a parenthesized one, the `if`, the `-`
or `not`.

Errors do not cascade. An expression whose type can't be known (an
unknown name, a function used as a value, the call of a non-function or
of an unknown name) has no type, and no error is reported for using it.
The arguments of such a call, and of a call with the wrong number of
arguments, are still checked on their own. An operator's result type
does not depend on its operands, a call of a known function has its
return type, and an `if` whose `then` branch has no type has the `else`
branch's type. An `==` or `!=` whose left operand has no type checks only
the right.

Every error of the file is reported, sorted by position. If there is any
error, nothing runs.

### Running

Items run in order: a `let` evaluates its expression and binds the name,
and a `print` writes its value and a line feed: an integer in decimal,
or `true` or `false`.

Operands are evaluated left to right, and so are arguments, before the
call. `and` and `or` evaluate their right operand only when it decides
the result. `/` rounds toward zero, and `%` takes the sign of its left
operand. These are runtime errors, at the operator's position, and stop
the program after the output so far:

- `division by zero`, for `/` or `%` by 0;
- `integer overflow`, when `+`, `-`, `*`, unary `-` or `/` gives a result
  outside the range of `int`.

The test programs recurse no deeper than a few thousand calls.

## Expected output

For each `tests/<name>.mini`, run `mini <name>.mini` from the `tests`
directory. Standard output must be `<name>.stdout`, standard error
`<name>.stderr`, and the exit status the number in `<name>.status`, all
exactly.
