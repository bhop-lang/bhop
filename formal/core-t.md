# Core-T: types and elaboration

Core-T states the type-directed decisions of a function body: which type
each expression has, which implicit conversion applies where, and which
values `try` unwraps. It is the T part of the plan in
[`docs/formal-core.md`](../docs/formal-core.md) (Part I). Section 8
describes the trace tool, `tools/formal/trace.py`, which checks the spec
citations and quotes of this file.

Types are computed from an expression's parts and the expected type
its context gives it. "Types are not inferred from later uses" (8.2).
A direct generic call can infer type arguments within that call from
its value arguments. These are fixed before the result is typed in its
context (§5.4).

**Conventions.**

- The spec in `spec/` is normative. Where this file and the spec differ,
  the spec wins and this file is wrong.
- Every rule cites its source in parentheses: a section number, then a
  rule number or a subsection name, as in "(3.10 rule 7)", "(8.2 rule
  2)", "(8.2 known types)" for "Decisions on known types". A quoted spec
  sentence follows its citation, or is followed by it. The trace tool
  (section 8) checks these anchors and quotes.
- A reference to a section of this file is written with `§`, as in §5.2,
  or as "section 5". A bare number names a spec section.
- Formal notation is in `text` blocks. `⊥` is "no expected type".

---

## 1. Scope

### 1.1 The fragment

Core-T covers every type-directed decision of a function body:

- **Types:** the primitive scalars, `bool`, `char`, `str`, `void`,
  `never`; `?T`, `T ! E`, tuples, fixed arrays `[n]T`; user structs and
  enums, generic or not; distinct types; the standard library's
  collections as generic structs; and, as the types of parameters only,
  slices, `dyn I`, the closure types and the block types (3.6).
- **Expressions:** names, untyped constants, `null`, calls and method
  calls with written or inferred type arguments, field access, `!`, optional
  chains, `??`, `try`, `fail`, `catch`, function literals, struct, enum,
  tuple and array literals, `.V`, `.{...}`, `.name(...)`, `if` and `match`
  expressions, the operators, and `move`.
- **Statements:** `let`, `var`, assignment, expression statements,
  `return`, blocks and `if` statements.
- **Generic definitions:** checked once, with their type parameters as
  types of their own (8.4).

### 1.2 Out, and why

| Out | Why it is safe to leave out |
|---|---|
| Moves, overlap, destruction | The memory checker's subject (Part II, chapter 7). Core-T computes types and elaborations only. |
| Patterns, `if let`, `for`, `while`, labels | No type-directed decision of their own: a pattern is checked against a known type. |
| Vectors, matrices, complex numbers, N-dimensional views | Lane-wise operators are their own operator rows (3.3); no decision that `?` and `!` do not make. |
| Raw pointers, `cstr`, `extern` declarations, unions | Chapter 13; written types throughout. |
| Concurrency, kernels, decorators | No decision beyond those in the fragment. |
| Finite instantiation (8.4) | An error of the instances a module needs, checked apart from the bodies. |

### 1.3 Relation to the rest

The system D (section 5) relates a body to its typing and its
elaboration, the body with every implicit conversion and every unwrap
written out. The memory checker (Part II) reads the elaboration. The
algorithm (section 6) computes D in one pass.

---

## 2. Syntax

### 2.1 Types

```text
T ::= prim | void | never | str | ?T | T ! E | (T, ..., T) | [n]T
    | D[T, ..., T]                          a named type, its arguments written
    | P                                     a type parameter of the definition
    | []T | []mut T | dyn I | fn(T...) R | do(T...)    parameters only (3.6)
```

### 2.2 Constants

An untyped constant has a class, `int` or `float`, and an exact value. A
constant expression built only from untyped constants keeps a class: `int`
when all its leaves are integer constants, `float` otherwise (2.7).

### 2.3 Expressions and statements

The forms of 1.1. Types and function values carry required type
arguments. A direct call can omit the whole list of the callee's own
arguments if the value arguments determine it (8.2). A receiver
instantiation supplies the arguments of its type.

---

## 3. Expected types

An expected type `X` is a type, or `⊥`. It flows from the context into an
expression.

### 3.1 Sources (8.2 rule 1)

"A declared binding type, a parameter type, the function's return type,
a field type, the target of an assignment, and the other operand of a
binary operator give an expression an expected type" (8.2 rule 1). A
condition expects `bool`, an index or a slice bound `usize`. "An
argument's expected type is its parameter's type, with the call's type
arguments put in" (8.2 rule 1). A binding without a written type gives
`⊥`.

### 3.2 Flow (8.2 rule 2)

"The expected type flows on through parentheses, into each branch of an
`if` or `match` expression" (8.2 rule 2), into the handler of a `catch`
when it is an optional, into each element of a tuple literal from a tuple
type, and into each element of an array literal written without its
element type from an array or slice type.

### 3.3 Looking through `?` and `!` (8.2 rule 3)

"An expected `?T` or `T ! E` passes `T` on in the same way, looking
through both layers" (8.2 rule 3), and the value then converts by 3.10
rules 1 and 7.

### 3.4 What an expected type does

"It never chooses a type argument, and an expression that has a type of
its own keeps it" (8.2). It gives a type to the forms that have none of
their own (untyped constants, `null`, the forms that start with `.`, array
literals without an element type, and the parameters of function
literals), and it decides the implicit conversions.

---

## 4. Conversions

"Conversions happen implicitly only where a value of another type is
expected" (3.10), by the nine rules of 3.10. "These conversions compose in
one way only" (3.10): a success (3.10 rule 7), then a wrap in an optional
(3.10 rule 1), then one base step. The function `conv(S, X)` gives the
coercion term, or fails.

```text
conv(S, S)            = id
conv(S, U ! E)        = ok ∘ conv'(S, U)          S ≠ U ! E
conv'(S, ?V)          = some ∘ base(S, V)          S ≠ ?V, or id when S = V
conv'(S, V)           = base(S, V)
base(S, V)            = one of 3.10 rules 2 to 5, 8 and 9, or fail
```

Rule 6 excludes implicit error-type conversions: an unwrap of `try` and
`fail` require the function's error type (§5.5).

---

## 5. The system D

### 5.1 Judgments

```text
Γ ⊢ e ⇐ X ⇝ e' : T      e checked against X, of type T, elaborated to e'
Γ ⊢ s ⇝ s' ⊣ Γ'         a statement, extending Γ
```

`X` may be `⊥`. When `X` is a type and `T ≠ X`, the elaboration applies
`conv(T, X)`; when that fails, the expression is `type-mismatch`.

### 5.2 Untyped constants

A constant checked against a numeric type takes it, when its value fits
(2.7). "A literal that nothing gives a type has its *default type*: `i64`
for an integer literal and `f64` for a floating-point literal" (2.7).
"No later use gives a constant a type" (2.7): the default is taken where
the constant is checked against `⊥`, at once. "Constants that meet in one
expression, as the operands of one operator, the branches of an `if` or
the elements of an array literal, take one default type, `f64` if one of
them is a floating-point constant" (2.7). "A constant beside a typed
value, as an operand or as a `match` pattern, takes that value's type"
(2.7). "An untyped constant that is the receiver of a method call is not
a context either" (2.7): it takes its default type.

```text
Γ ⊢ c ⇐ N ⇝ c : N          c of class k fits the numeric type N
Γ ⊢ c ⇐ ⊥ ⇝ c : dflt(k)    dflt(int) = i64, dflt(float) = f64
```

### 5.3 Bindings

A `let` or `var` with a written type `T` checks its initializer against
`T`. Without one, it checks it against `⊥` and takes its type: "A `let`
or `var` without a type takes the type of its initializer, and an untyped
constant there takes its default type at once (2.7)" (8.2). An
initializer whose form has no type of its own, such as `null` or `.Red`,
is `missing-expected-type` against `⊥`.

```text
Γ ⊢ e ⇐ T ⇝ e' : T                   Γ ⊢ e ⇐ ⊥ ⇝ e' : T
-------------------------------      -------------------------------
Γ ⊢ let x: T = e ⇝ … ⊣ Γ, x: T       Γ ⊢ let x = e ⇝ … ⊣ Γ, x: T
```

The type of a binding is never a parameter-only type (3.6): a binding
that would take one is `parameter-only-type`.

### 5.4 Calls

A call with written type arguments uses the tuple `θ` directly. Each
argument is checked against its parameter's type with `θ` put in (8.2
rule 1), from left to right: "Within an expression, its parts are checked
from left to right" (8.2, decisions on known types). "The one exception
is an operand that takes its type only from the other operand, such as an
untyped constant, `null` or `.V`, which is checked after it" (8.2,
decisions on known types). A method of a generic type takes the type's
arguments from its receiver.

```text
f : ∀ P. (T1, ..., Tn) → R      |θ| = |P|      Γ ⊢ ai ⇐ Ti[θ/P] ⇝ ai' : _
---------------------------------------------------------------------------
Γ ⊢ f[θ](a1, ..., an) ⇐ X ⇝ body(f, θ)(a1', ..., an') : R[θ/P]
```

For an inferred call, start with the receiver's type arguments and an
unknown for each remaining parameter in `P`. Walk the value arguments
left to right. For a substituted parameter still containing unknowns,
match its argument type structurally against that parameter (8.2, type
arguments and expected types). Check a parameter with known type under
the ordinary expected-type rule. After the walk, default unbound numeric
literals and require that every unknown has a type, giving `θ`. Check the
constraints of the primary on `θ`. The expected result `X` does not
participate in this walk.

In both forms, `body(f, θ)` chooses the exact specialization for the
resolved generic name and tuple, or the generic body instantiated with
`θ` (8.2, exact specializations).

### 5.5 `try`

The statement `try for` "propagates the error result of the selected traversal method" (9.3).
`try e` "evaluates `e` and propagates the errors that arise in it" (9.3).
"It covers the whole expression to its right" (9.3).

The values it unwraps are decided by position. Within the operand,
unwrapped are "the operand itself, by one layer" (9.3), and "every other
error union in it, used as a receiver" or in the other value positions,
"except where its position takes an error union as it is" (9.3): the left
operand of `catch`, the operand of a `match` expression, and a value whose
expected type is an error union. "The expected type wins in every
position" (9.3). "An `if` or `match` expression in the operand is a value
like any other" (9.3): its type decides, at its position.

"Which values are unwrapped is decided on the types known at the `try`"
(9.3), which with no later uses are all of them (§5.6). "In a generic
function, which values are unwrapped is decided on the definition, with
types as they are written there, for every instance alike" (9.3).

The expected type of the operand: "its expected type `X` gives `e` the
expected type of that value" (9.3), `X` itself, or `U` when `X` is
`U ! E`. "Unwrapping removes one layer of an error union, the outer one"
(9.3). "An error union is unwrapped where it is used, after it is
evaluated and before anything that follows it" (9.3); "The operand of
`try` does not reach into the body of a function literal" (9.3).

Each unwrapped error must have the function's error type: "The enclosing
function must return `U ! E2`, and each unwrapped error of type `E1` must
have the same type as `E2`" (9.3). "`try` propagates the error without
changing its type" (9.3). A different error type is
`error-type-mismatch` at the unwrap: "The location of
an unwrap is the last token of the unwrapped expression" (9.3).

The errors of a `try` as a whole (9.3): "`try` can be used only in a
function whose result type is an error union" (9.3), else
`propagate-outside-error-union`; and "A `try` whose operand has nothing to
unwrap is an error" (9.3), `try-without-error`.

### 5.6 Decisions on known types

"Each such decision is made on the types known at that expression, which
are all of them" (8.2, decisions on known types): with written type
arguments and bindings typed at once, the type of every part of an
expression is known when the expression is checked. The decisions are
those of 8.2 known types: the unwraps of `try`, the flattening of an
optional chain and the form of `??` (5.5), the operands of `!` and
`catch`, what `null` and the forms that start with `.` stand for, the
implicit conversion, and the member a name finds. "In a generic
definition, the decisions are made on the types as written there" (8.2,
decisions on known types).

### 5.7 Operators

"The comparison operators apply to built-in types only, and call no
code" (5.4). An operator on a struct, a tuple, an array, an enum with a
payload variant or a `shared T` is `invalid-operand-type`; a distinct
type keeps the operators of its underlying type when that is a number,
`bool` or `char` (3.3).

---

## 6. The algorithm

One walk over the body, left to right, in the order of §5.4, carrying the
expected type down and the type up. Each rule of D is syntax-directed:
given `Γ`, `e` and `X`, at most one rule applies, and its premises are on
the parts of `e`. So the walk is D read as a function, and it
terminates on the size of the body. Call inference keeps temporary type
bindings within the call. No variable remains open for a later use and
no literal is defaulted at the end of the body. Each decision of §5.6 is
made when its expression is checked, on types already computed.

The frontend's checker (`compiler/BunnyHopper/Sema/Check.lean`) follows this
walk. Its proofs relate it to the typing rules of `compiler/BunnyHopper/Spec`.

---

## 7. What changed

The earlier Core-T modelled inference. The redesign removed:

- inference variables, and the types a later use fixed (2.7, 8.2): a
  binding takes its type at once (§5.3);
- inference through constraints. Direct call inference is local to the call
  (§5.4);
- function literals that waited for their parameter types: a literal's
  parameter types come from its expected type, or are written;
- literal defaulting at the end of the body (§5.2);
- references, `ref` and view types, and the conversions to them;
- operators on declared types through `Eq` and `Ord` (§5.7).

The decision table of the earlier calculus is §5.6, where every row is
decided on known types.

---

## 8. Trace anchors

`tools/formal/trace.py` checks this file against `spec/`. It prints each
problem as `formal/core-t.md:line: message` and exits 1, or a summary.

**References.** Every bare section number names a section of `spec/`. A
rule qualifier ("8.2 rule 2") names a numbered list item of that section;
a subsection qualifier ("8.2 known types", "8.2, decisions on known
types") names a `###` heading of it.

**Quotes.** A quoted sentence is a spec quote when it follows a reference
in the same sentence or a parenthesized reference follows it. It must
occur in what the reference names, modulo whitespace, line breaks,
emphasis, Markdown links and the case of its first letter. An ellipsis
matches any text.

**Coverage.** Each rule of 8.2 and its subsection "Decisions on known
types" is cited by name. Each paragraph and list item of 9.3 is cited, by
a checked quote from it, a qualifier whose words occur in it, or a
diagnostic slug of it next to a 9.3 reference, unless the table below
lists it as outside Core-T.

| Spec | Paragraph | Why it is outside Core-T |
|---|---|---|
| 9.3 | "`try e` is a value, not a place (6.2)" | Places are the memory checker's; `try` is never one. |
| 9.3 | "Since `try` has the lowest precedence, it is never the operand of an operator" | Syntax, fixed by the grammar (Appendix A) before D. |
| 9.3 | "There is no postfix `?` for errors" | Syntax and a parse-time diagnostic; no type is involved. |

---

## 9. Questions

None are open.
