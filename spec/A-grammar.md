# Appendix A. Grammar

This appendix gives the complete syntax of BunnyHopper. Where the chapters show
syntax by example, this grammar is normative.

The grammar is LALR(1): it has no conflicts, so every program has at most one
parse, and it can be parsed without knowing what any name refers to (see
[2.2](02-lexical.md#22-design-constraint-context-free-grammar)). This is
checked mechanically by `tools/grammar/check.py`, which reads the grammar from
this file, builds the parse table, reports any conflict, and parses every code
example in the specification.

## A.1 Notation

```
rule      = alternative | alternative ;     (* definition, ended by ; *)
"text"                                      (* a keyword or punctuation token *)
IDENT                                       (* a token class from chapter 2 *)
( ... )                                     (* grouping *)
x?  x*  x+                                  (* optional, zero or more, one or more *)
rule \ "t"                                  (* rule, except forms that begin with token t *)
rule \ ( "t" | "u" )                        (* rule, except forms that begin with t or u *)
```

The `\` operator expresses the few places where a token at the start of a
construct decides how it is read. Each use is explained in A.8.

The token classes are defined in [chapter 2](02-lexical.md):

| Class | Tokens |
|---|---|
| `IDENT` | identifiers, including contextual keywords where they are not keywords |
| `INT`, `FLOAT` | numeric literals; byte literals (`b'a'`) are `INT` |
| `CHAR` | character literals |
| `STRING` | string literals, including raw strings |
| `CSTRING`, `BSTRING` | `c"..."` and `b"..."` literals |

Contextual keywords (2.5) appear in this grammar either as quoted tokens
(`"task_local"`, `"once"`), which are keywords only in the
positions where the grammar uses them, or as `IDENT`s whose spelling the
compiler checks (`cancelled`, and the options of `spawn` and
`scope`). In a type, `once` is a qualifier only when the next token is `fn`;
otherwise it remains an identifier. In a generic parameter list `scoped`
is a qualifier only before a parameter name. In a view type `rank` is a
keyword after `[` only when followed by an integer literal.

## A.2 Modules and declarations

```ebnf
module          = ( attribute* ( import module | item ( attribute* item )* ) )? ;

import          = "import" STRING ( "as" IDENT )? ";" ;

item            = "pub"? declaration ;

declaration     = function
                | extern_function
                | extern_global
                | static_assert
                | struct
                | enum
                | union
                | interface
                | type_declaration
                | binding
                | "task_local" var_binding
                | "once" let_binding ;

attribute       = "@" IDENT ( "." IDENT )* ( "(" ( attribute_arg ( "," attribute_arg )* )? ")" )? ;
attribute_arg   = IDENT "=" expr | argument ;

binding         = let_binding
                | var_binding ;
let_binding     = ( "let" | "const" ) binding_name ( ":" type )? ( "=" expr )? ";" ;
var_binding     = "var" binding_name ( ":" type )? ( "=" expr )? ";" ;
binding_name    = IDENT | "(" binding_name ( "," binding_name )+ ")" ;
```

Imports, including conditional imports, precede non-import declarations in each
source file. Attributes may precede either form;
imports accept only `@when` (4.7). The `@IDENT(...)` primary is parsed so misplaced
or malformed compiler input operations can receive a diagnostic: `@define`,
`@embed_str` and `@embed_bytes` may initialize a module-level `const` (4.1);
`@define`, `@defined` and `@version` also have specific uses inside `@when`
(4.7). They are not general expressions.

### Functions

```ebnf
function        = fn_modifier* ( ( "pure" | "hermetic" ) fn_modifier* )?
                  "fn" function_name
                  "(" params? ")" return_type?
                  ( block | ";" ) ;

return_type     = type_prefix* base_type ( "!" error_type )?
                | type_prefix* function_type ;

fn_modifier     = "unsafe" | "kernel" "?"? ;

function_name   = IDENT generic_params? ( "." IDENT generic_params? )?
                  ( ":" ":" type_args )? ;

params          = param ( "," param )* ;
param           = ( "mut" | "move" )? "self"
                | IDENT ":" mode? type
                | IDENT ":" ".." "dyn" type ;
mode            = "mut" | "move" | "uninit" ;

extern_function = "extern" "kernel"? "fn" IDENT
                  "(" ( param ( "," param )* ( "," ".." )? | ".." )? ")"
                  return_type? ";" ;

extern_global   = "extern" ( "var" | "const" ) IDENT ":" type ";" ;

static_assert   = "static_assert" "(" expr ( "," STRING )? ")" ";" ;

generic_params  = "[" generic_param ( "," generic_param )* "]" ;
generic_param   = "scoped"? IDENT ( ":" type ( "+" type )* )? ;
```

A non-extern function without a body (`;`) is allowed only in an interface (A.7). An
`extern fn` declaration names a C function and never has a body; a final
`..` marks a C variadic function (13.4). An `extern kernel fn` declares a
non-variadic external kernel helper (12.5), also without a body.

### Types and interfaces

```ebnf
struct          = "struct" IDENT generic_params? conformance?
                  "{" field* "}" ;
field           = attribute* "pub"? IDENT ":" type ( "=" expr )? ";" ;
conformance     = ":" type ( "," type )* ;

enum            = "enum" IDENT generic_params? conformance? "{" variant* "}" ;
variant         = attribute* IDENT "{" field* "}"
                | attribute* IDENT "(" type ")" ";"
                | attribute* IDENT ( "=" expr )? ";" ;

union           = "union" IDENT "{" field* "}" ;

interface       = "interface" IDENT generic_params? conformance?
                  "{" function* "}" ;

type_declaration
                = "type" IDENT generic_params? "=" type ";"
                | "type" IDENT generic_params? "=" "distinct" type ";" ;
```

## A.3 Types

```ebnf
type            = type_prefix* base_type ( "!" error_type )?
                | type_prefix* function_type
                | block_type ;

error_type      = type_prefix* named_type ;

element_type    = type_prefix* base_type
                | type_prefix* function_type ;

type_prefix     = "?" | "&" "mut"?
                | "*" | "*" "const"
                | "[" expr? "]" | "[" expr? "]" "mut"
                | "[" "rank" INT "]" | "[" "rank" INT "]" "mut"
                | "shared" | "dyn" ;

base_type       = named_type | tuple_type ;
tuple_type      = "(" type "," type ( "," type )* ")" ;
named_type      = type_segment ( "." type_segment )*
                | "Self" ;
type_segment    = IDENT type_args? ;
type_args       = "[" type_arg ( "," type_arg )* "]" ;
type_arg        = type \ "("
                | tuple_expr "!" error_type
                | expr \ ( IDENT | "Self" | "fn" | "pure" | "hermetic" | "[" | "*" | "&" ) ;

function_type   = ( "extern" | "pure" | "hermetic" | "once" )? "fn" "(" ( fn_param ( "," fn_param )* )? ")"
                  type? ;
block_type      = "do" "(" ( fn_param ( "," fn_param )* )? ")" ;
```

Prefixes apply to the named type that follows them, and `!` binds more loosely
than any prefix: `?T ! E` is `(?T) ! E`. A function type's return type extends
as far as possible: `fn(A) R ! E` is a function returning `R ! E`. A function
type takes at most one of `extern`, `pure` and `hermetic` (3.7); `pure fn`
and `hermetic fn` begin a type where a type is expected, a function literal
(5.11) in an expression, and a declaration everywhere else. A block type `do(A, mut B)` takes no prefix and
has no result type (3.7).

## A.4 Statements

```ebnf
block           = "{" stmt* "}" ;
value_block     = "{" stmt* ( expr \ ( "unsafe" | "match" | "@" ) )? "}" ;

stmt            = binding
                | "@" IDENT var_binding
                | "@" IDENT ( "(" INT ")" )? ( while_stmt | for_stmt )
                | expr \ ( "unsafe" | "match" | "@" ) ( assign_op expr )? ";"
                | block
                | "unsafe" block
                | if_stmt
                | while_stmt
                | for_stmt
                | match_stmt
                | select_stmt
                | scope_stmt
                | parallel_stmt
                | "return" expr? ";"
                | "fail" expr ";"
                | "break" IDENT? ";"
                | "continue" IDENT? ";"
                | "defer" stmt
                | "errdefer" ( "(" IDENT ")" )? stmt \ "("
                | "assert" "(" expr ")" ";"
                | asm_stmt ;

assign_op       = "=" | "+=" | "-=" | "*=" | "/=" | "%=" | "+%=" | "-%=" | "*%="
                | "&=" | "|=" | "^=" | "<<=" | ">>=" ;

if_stmt         = "if" "(" expr ")" block else_part?
                | "if" "let" "(" patterns "=" "mut"? expr ")" block else_part? ;
else_part       = "else" block | "else" if_stmt ;

while_stmt      = label? "while" "(" expr ")" block ;
for_stmt        = label? "try"? "for" "(" for_vars "in" expr ")" block ;
for_vars        = for_var ( "," for_var )? ;
for_var         = ( "mut" | "&" )? IDENT | "(" for_var ( "," for_var )+ ")" ;
label           = IDENT ":" ;

match_stmt      = "match" "(" "mut"? expr ")" "{" match_arms "}" ;
match_arms      = ( match_head arm_expr "," | match_head value_block ","? )*
                  ( match_head arm_expr )? ;
match_head      = patterns ( "if" "(" expr ")" )? "=>" ;
arm_expr        = expr | jump ;

select_stmt     = "select" "{" select_arms "}" ;
select_arms     = ( select_head arm_expr "," | select_head value_block ","? )*
                  ( select_head arm_expr )? ;
select_head     = ( IDENT "=" )? expr "=>" ;

scope_stmt      = "task_scope" options? block ;
options         = "(" option ( "," option )* ")" ;
option          = IDENT ( "=" expr )? ;

parallel_stmt   = "parallel" "(" ( IDENT "," )? parallel_bind ( "," parallel_bind )* ")" block ;
parallel_bind   = "mut" IDENT "in" expr ;

asm_stmt        = "asm" IDENT? "(" STRING ( "," asm_clause )* ","? ")" ";" ;
asm_clause      = "in" "(" asm_reg ")" expr
                | "out" "(" asm_reg ")" asm_operand
                | "const" expr
                | IDENT "=" asm_named_rhs
                | IDENT "(" asm_reg ")" asm_operand? ;
asm_named_rhs   = "in" "(" asm_reg ")" expr
                | "out" "(" asm_reg ")" asm_operand
                | "const" expr
                | IDENT "(" asm_reg ")" asm_operand ;
asm_operand     = "mut" expr
                | expr ( "=>" "mut" expr )? ;
asm_reg         = IDENT | STRING ;
```

## A.5 Expressions

Each level lists the operators of one row of the precedence table in
[5.2](05-expressions.md#52-operator-precedence), from lowest to highest.

```ebnf
expr            = "try" expr
                | ( "pure" | "hermetic" )? "fn" "(" ( fn_param ( "," fn_param )* )? ")" "=>" expr
                | "if" "(" expr ")" branch "else" branch
                | coalesce ;
branch          = expr | jump ;

coalesce        = or_expr
                | or_expr "??" ( coalesce | jump )
                | or_expr "catch" catch_handler ;
catch_handler   = "(" IDENT ")" handler
                | handler \ "(" ;
handler         = block | coalesce | jump
                | "if" "(" expr ")" branch "else" branch ;
jump            = "return" expr?
                | "fail" expr
                | "break" IDENT?
                | "continue" IDENT? ;

or_expr         = or_expr "||" and_expr | and_expr ;
and_expr        = and_expr "&&" comparison | comparison ;
comparison      = range ( compare_op range )?
                | range "is" "not"? variant_ref ;
variant_ref     = "." IDENT
                | IDENT ( "." IDENT )+ ;
compare_op      = "==" | "!=" | "<" | "<=" | ">" | ">="
                | ".==" | ".!=" | ".<" | ".<=" | ".>" | ".>=" ;
range           = bit_or
                | bit_or? ( ".." | "..=" ) bit_or? ;
bit_or          = bit_or "|" bit_xor | bit_xor ;
bit_xor         = bit_xor "^" bit_and | bit_and ;
bit_and         = bit_and "&" shift | shift ;
shift           = shift ( "<<" | ">>" ) additive | additive ;
additive        = additive ( "+" | "-" | "+%" | "-%" ) multiplicative
                | multiplicative ;
multiplicative  = multiplicative ( "*" | "/" | "%" | "*%" ) cast | cast ;
cast            = cast "as" named_type | unary ;

unary           = ( "-" | "!" | "~" | "*" | "move" | "&" "mut"? ) unary
                | "spawn" options? unary \ "("
                | postfix ;

postfix         = postfix_op | tuple_expr ;
postfix_op      = postfix "." IDENT
                | postfix "." INT
                | postfix "?." IDENT
                | postfix "?." INT
                | postfix "?" "[" index_arg ( "," index_arg )* "]"
                | postfix_op "!"
                | postfix "(" ( argument ( "," argument )* ","? )? ")"
                | postfix "(" ( argument ( "," argument )* ","? )? ")"
                  "do" "(" ( fn_param ( "," fn_param )* )? ")" block
                | postfix "[" index_arg ( "," index_arg )* "]"
                | postfix "{" ( initializer ( "," initializer )* ","? )? "}"
                | primary ;
tuple_expr      = "(" index_arg "," index_arg ( "," index_arg )* ")" ;

argument        = ( "mut" | "uninit" ) expr
                | ".." bit_or
                | index_arg \ ".." ;
index_arg       = expr | type_only ;
type_only       = ( "?" | "*" "const" | "shared" | "dyn" )
                  element_type
                | "[" expr? "]" "mut"? element_type
                | "[" "rank" INT "]" "mut"? element_type
                | function_type ;
initializer     = IDENT "=" expr | expr ;

primary         = INT | FLOAT | CHAR | STRING | CSTRING | BSTRING
                | "select" "(" "mut" expr ( "," expr )? ")"
                | "true" | "false" | "null"
                | IDENT | "self" | "Self"
                | "." IDENT
                | "." "{" ( initializer ( "," initializer )* ","? )? "}"
                | "(" expr ")"
                | "[" expr? "]" element_type "{" ( initializer ( "," initializer )* ","? )? "}"
                | "[" expr "]" "{" ( initializer ( "," initializer )* ","? )? "}"
                | ( "pure" | "hermetic" )? "fn" "(" ( fn_param ( "," fn_param )* )? ")" type? block
                | "match" "(" "mut"? expr ")" "{" match_arms "}"
                | "unsafe" value_block
                | "@" IDENT "(" ( argument ( "," argument )* )? ")" ;

fn_param        = IDENT ":" mode? type
                | mode? type ;
```

## A.6 Patterns

```ebnf
patterns        = pattern ( "," pattern )* ;
pattern         = pattern_path ( "(" pattern ")" )?
                | "." IDENT ( "(" pattern ")" )?
                | literal_pattern ( "..=" literal_pattern )?
                | "null"
                | "(" pattern "," pattern ( "," pattern )* ")" ;
pattern_path    = IDENT ( "." IDENT )* ;
literal_pattern = INT | FLOAT | CHAR | STRING | "true" | "false"
                | "-" INT | "-" FLOAT ;
```

## A.7 What the grammar accepts beyond the language

The grammar is deliberately more permissive than the language in a few places.
The compiler rejects these forms after parsing, with a specific error rather
than a syntax error:

- **Explicit specialization keys** parse after a function name. They require
  a concrete declaration and a same-name generic primary (8.2).
- **String range patterns** parse, but are rejected (`type-mismatch`, 6.6).
  Literal string patterns remain valid.
- **Types and expressions share syntax inside brackets and arguments.** In
  `a[b]`, the parser does not know whether `a` is a value being indexed or a
  generic being instantiated, so `b` may be an expression or a type. `*T`
  parses as a dereference and is read as a pointer type when a type is
  expected. Forms that can only be types (`?T`, `shared T`, `dyn I`,
  `fn(A) R`, ...) are accepted in brackets and call arguments, which also
  lets `sizeof(?T)` be written.
- **Composite literals after any postfix expression.** `T{ ... }` parses after
  any postfix expression; the compiler checks that `T` names a type.
- **Array lengths** are any expression, and `_` parses as one because it is
  an `IDENT`. The compiler accepts `_` only as the length of an array literal
  (5.8); `[_]T` in a type is rejected.
- **View ranks** are integer literals: `[rank 0]T` and `[rank 1]T` parse,
  but a view rank must be at least two (`invalid-view-rank`, 3.6).
- **Several indices** `a[i, j]` parse after any postfix expression; only an
  N-dimensional view takes more than one, one per dimension (5.7).
- **Assignment targets** are any expression; the compiler checks that the left
  side is a mutable place (6.2), and that an expression statement has one of
  the forms of 6.9; `if (c) f() else g();` parses but is rejected. So do
  `try f().x = 1;`, whose left side is a `try` expression (9.3), and
  `a?.b = 1;`, whose left side is an optional chain (5.5).
- **Range expressions with an omitted bound** parse anywhere, but are valid
  only directly inside slice brackets (5.7, 5.13). As an argument of a call,
  `..e` is a spread instead (rule 13 of A.8). An inclusive range must
  have an upper bound: `a[i..=]` and `a[..=]` are rejected.
- **Payload fields** share the `field` rule of structs, so `pub` parses on
  them; the compiler rejects it, since payload fields are visible wherever
  their enum is (4.5).
- **Tuple types in brackets and arguments** parse as tuple expressions, whose
  elements may be types by the rule above: in `Map[str, (u32, ?str)]`,
  `(u32, ?str)` is a tuple expression read as a type. `t.0` parses after any
  postfix expression and with any integer; the compiler checks that `t` is a
  tuple and that the index is in range.
- **Spread arguments** `..e` parse as any argument of a call or an
  attribute; only the last argument of a call to a function whose last
  parameter is an argument pack may be a spread, and it is then the pack's
  only argument (4.2).
- **Named attribute arguments** parse on any attribute, but only `@optimize`
  and `@expect_codegen` accept them (`invalid-attribute-argument`, 4.7).
- **Named and positional initializers** may be mixed in the grammar; a literal
  must use one or the other.
- **Parameters of function types, block types, function literals and
  block arguments** share one rule. The parameters of a function type or a
  block type are modes and types, never named
  (`named-function-type-parameter`, 3.7). The parameter of a function
  literal is `name: mode? type`, or, where the type is taken from the
  expected type (5.11), a name alone, which parses as a type. The
  parameter of a block argument is a name with the mode its block type
  gives it, `do (x)`, `do (mut x)` or `do (move x)`, which parses as
  `mode? type`; a mode that differs from the block type's is
  `block-parameter-mode` (5.15). Any other form is
  `invalid-function-literal-parameter`, also `do (x: i64)` and
  `do (v: mut u64)`; `do (mut x: i64)` does not parse (`syntax-error`).
- **Block types** `do(...)` parse wherever a type does; the compiler
  accepts one only as the type of a parameter (`parameter-only-type`, 3.6).
- **Block arguments** parse after any call; the compiler checks that the
  callee's last parameter has a block type (5.15).
- **The operand of `move`** is any unary expression; the compiler accepts
  only a place (5.14), so `move f()` and `move -x` parse and are rejected
  (`move-not-a-place`). `move` is an expression, also as the operand of
  `match`, `if let` and `for`; `for (x in move xs)` consumes its sequence
  (6.5).
- **`let` without an initializer** parses, because `let`, `const` and `var`
  share a rule; only a `var` may omit it (4.1). Likewise `once const` parses
  and is rejected.
- **Modifiers** (`unsafe`, `kernel`, `pure`, `hermetic`) may be combined
  on a non-extern function; chapters 12–14 say which combinations are valid.
  An external function permits only `extern fn` or `extern kernel fn` in
  that order. The latter parses with `..` or an omitted result but rejects
  either during signature checking (`invalid-extern`, 12.5).
  The grammar permits at most one of `pure`
  and `hermetic`, once (`syntax-error`, 14.1).
- **Options** of `spawn` and `scope` are any names, each with an optional
  value, in any number; the compiler checks the names and values, and that
  no option is repeated (11.2, 11.3).
- **Select arms** are expressions. The default arm `_ => ...` and the arm
  `cancelled => ...` parse as identifier arms, and the compiler recognizes them
  by spelling (11.5).

## A.8 Disambiguation rules

These rules decide the few places where the same tokens could start two
different constructs. Each is part of the language, and the grammar above
encodes all of them.

1. **Conditions are parenthesized.** Every expression that is directly
   followed by a block is in parentheses: the conditions of `if`, `while`,
   `for` and `match`, and the parameters of a block argument. So in
   `if (p == Vec2{ x = 0, y = 0 }) {`, the `{` after `)` always starts the
   body.
2. **`catch (` always binds the error.** After `catch`, a `(` always begins the
   error binding `(name)`. A handler that begins with a parenthesized
   expression must be written without the outer parentheses.
3. **`spawn (` always begins spawn options.** To spawn a call through a
   parenthesized expression, bind it to a name first.
4. **`errdefer (` always binds the error,** for the same reason as `catch`.
5. **A statement beginning with `unsafe` or `match` is a statement.** It is an
   `unsafe` block statement or a `match` statement. An expression statement,
   and the final expression of a block with a value, cannot begin with
   `unsafe` or `match`; parenthesize the expression if needed.
6. **Type arguments in types.** Inside the brackets of a type, an argument that
   begins like a type (including `pure fn` and `hermetic fn`) is a type,
   except for the parenthesized forms in rule 11. A
   constant argument that begins with a name must be parenthesized:
   `vec[f32, (W * 2)]` for a constant `W`. A plain constant name such as
   `vec[f32, N]` needs no parentheses; the compiler reads it as a constant.
7. **Error union type arguments in expressions.** Inside the brackets of an
   expression, such as `List[T].new()`, a type argument cannot be an error
   union whose first token is a name: `List[u32 ! E].new()` is not valid. Use a
   type alias, or write the type in a declaration and initialize it with
   `.new()`.
8. **`try` and `=>` bodies have the lowest precedence.**
   `try` and the body of `fn(x) => e` extend as far right as possible; to combine one with other operators, put it in
   parentheses. `try` is never the right operand of a binary operator, nor
   the operand of a prefix operator: `a + try f()` and `-try f()` are not
   programs, and are written `try a + f()` and `try -f()`.
9. **`as` takes a named type.** The target of `as` is a type name, possibly
   qualified and with type arguments. Conversions to other forms of type do not
   exist.
10. **`if (c) {` begins an `if` statement.** After the condition, a `{` always
    begins a block, so an `if` expression's first branch cannot begin with
    `{`. Like `try`, an `if` expression's `else` branch extends as far
    right as possible. A branch may be a jump (`branch`), as may the handler
    of a `catch` and the right side of `??`, but a jump is never an operand
    or an argument: `f(return 0)` is not a program. The operand of a
    `return` or `fail` branch is a whole expression, so in the first branch
    it ends at `else`, and in the `else` branch it extends as far right as
    possible.
11. **A type argument that begins with `(` is a tuple.** Inside the brackets
    of a type, a `(` begins a tuple type, written with the expression syntax
    above and optionally followed by `! E`: `Task[(u32, u32) ! IoError]`. An
    element of such a tuple cannot itself be an error union whose first token
    is a name; use a type alias. A constant argument that begins with a name
    is therefore written in parentheses: `vec[f32, (W * 2)]`, or
    `vec[f32, (W) * 2]`, where only the name is parenthesized.
12. **Digits after `.` are a tuple index.** `t.0.1` lexes as `t . 0 . 1`, not
    as `t .` followed by the float `0.1`.
13. **An argument that begins with `..` is a spread.** In the arguments of a
    call, `..e` forwards an argument pack (4.2), never a range with no lower
    bound. Its operand binds like a range bound, so `f(..a + b)` spreads
    `a + b`. A range argument `..=e`, and an open range in parentheses
    `(..e)`, are still ranges.
14. **`?` and `!` after an expression.** After a postfix expression, the
    token `?.` begins an optional chain (`a?.b`, `a?.m()`, `a?.0`), and so
    does `?` followed by `[` (`a?[i]`); `!` is an asserting unwrap (`a!`).
    A parenthesized tuple is never optional, and `!` does not follow one
    directly: `(a, b)!` is not a program, so that in a type argument
    `(A, B) ! E` is an error union (rule 11). Any other `?` there is not a program; the compiler reports it as
    `postfix-question`, suggesting `try` (9.3). Tokens are formed greedily
    (2.6), so `a!=b` is `a != b` and `a??.B` is `a ?? .B`.
15. **`do` after a call begins its block argument.** A block argument
    follows the closing parenthesis of a call's arguments, which are always
    written, also when there are none: `c.each() do (x) { ... }`. Its
    parameters are always in parentheses, also when there are none:
    `retry(3) do () { ... }`. A call with a block argument is an expression
    like any call, so as a statement it ends with `;`.
16. **Brackets after a method name are its type arguments.** In
    `e.m[a](args)`, the brackets that follow a member name and are
    followed by `(` are always the type arguments of the method `m`, never
    an index into a field `m`. To call a function value held in an
    element of a field, parenthesize the element: `(e.m[i])(args)`.

## A.9 Checking the grammar

```
python3 tools/grammar/check.py
```

The checker extracts the `ebnf` blocks of this appendix, converts them to plain
productions, builds the LALR(1) parse table, and fails if it finds any conflict
or any position where a contextual keyword and an identifier could both
appear. It then parses every code example in chapters 1–14 and in the
documents under `docs/`, and checks that no code, including inline code in
the text, uses a reserved word as a name. A change to the syntax must keep
the checker passing.
