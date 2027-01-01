# Culebra Language Specification

This document defines the syntax and runtime semantics of the Culebra
programming language. It is normative: both engines — the bytecode VM's
executor and its LLVM lowering (`--jit` and AOT) — are required to
implement what this document says, and a divergence between them or from
this text is a bug.

For an introductory tour with runnable examples, see
[`handbook.md`](handbook.md). For API reference of the standard library see
[`stdlib.md`](stdlib.md).

## Table of contents

1. [Overview and philosophy](#1-overview-and-philosophy)
2. [Lexical structure](#2-lexical-structure)
3. [Grammar](#3-grammar)
4. [Types](#4-types)
5. [Values and identity](#5-values-and-identity)
6. [Variables and scope](#6-variables-and-scope)
7. [Expressions](#7-expressions)
8. [Strings and interpolation](#8-strings-and-interpolation)
9. [Arrays](#9-arrays)
10. [Objects](#10-objects)
    * [`class` sugar](#class-sugar)
    * [Operator overloading](#operator-overloading)
    * [Tuples](#tuples)
    * [Sets](#sets)
11. [Functions and closures](#11-functions-and-closures)
    * [Generators (`yield`)](#generators-yield)
12. [Control flow (`if`, `cond`, `while`, `for`)](#12-control-flow)
13. [Pattern matching (`match`)](#13-pattern-matching)
14. [Optional type annotations](#14-optional-type-annotations)
    * [Sum types (`enum`)](#sum-types-enum)
    * [Traits and protocols](#traits-and-protocols)
15. [Error handling](#15-error-handling)
16. [Algebraic effects](#16-algebraic-effects)
17. [Memory model (RC + cycle collector)](#17-memory-model)
18. [Built-in type methods (incl. iterator protocol)](#18-built-in-type-methods)
19. [Core built-in functions](#19-core-built-in-functions)
20. [Multimethods](#20-multimethods)
21. [Decorators](#21-decorators)
22. [Command-line interface](#22-command-line-interface)
23. [Known limitations](#23-known-limitations)
24. [Modules](#24-modules)
25. [Appendix: VM ↔ JIT divergence](#25-appendix-vm--jit-divergence)

---

## 1. Overview and philosophy

Culebra is a dynamically-typed scripting language. Its priorities
are:

* **Orthogonal features.** New capability arrives as a feature that
  composes with the rest, not as a special case in the grammar.
* **One front end, two engines.** A bytecode VM and an LLVM ORC JIT
  are two consumers of the same parser, AST, and bytecode compiler,
  so features must be implementable in both.
* **Predictable memory.** Reference counting in both engines; a
  cycle collector reclaims cyclic garbage.

The language is dynamic at its core. Type annotations are optional and
enforce their invariants at runtime boundaries only; they do not turn
Culebra into a statically-typed language.

---

## 2. Lexical structure

### Source encoding

Source text is UTF-8. Identifiers use ASCII only.

### Line terminators and whitespace

Line terminator: `\n`. Whitespace: space, tab, and the line terminator.

A file with CRLF (`\r\n`) endings is accepted: the source is normalized to LF
before it is parsed, so a checkout with CRLF endings behaves exactly like one
with LF — including inside triple-quoted and raw string literals, where a
stray `\r` would otherwise be part of the value. `culebra fmt` writes LF.

A lone `\r` — one not followed by `\n` — is a syntax error rather than a third
kind of line ending. It is either an old-Mac line ending or a stray byte, and
which one changes what the program means.

### Comments

* Line comments: `# ...` or `// ...` until end of line or end of file.
* Block comments: `/* ... */`, not nestable.

### Identifiers

    IdentInitChar <- [a-zA-Z_]
    IdentChar     <- [a-zA-Z0-9_]
    IDENTIFIER    <- IdentInitChar IdentChar*

Identifiers are case-sensitive.

Seven names belong to the implementation, which writes them into the
code it makes of an effect body (§16): `__unbound`, `__bound`,
`__bound_in`, `__var`, `__let`, `__declare` and `__take`. Declaring one
is a `SyntaxError`.

### Keywords

Reserved words that cannot name a variable:

    nil  true  false  mut  debugger  return  while  for  in  if  unless  else
    fn  match  break  continue  throw  try  catch  defer
    class  trait  enum  import  export  yield

Assigning to one is a `SyntaxError` (`let class = 1`). The reservation
covers the assignment target only: a parameter, a `for` variable, an
object key, and a property name are all positions where no keyword can
start, so they accept any of these words. The one exception is `fn`,
which cannot be declared in any position (§11, Recursion).

Four of them — `return`, `throw`, `break`, `continue` — are the
exception when *read* rather than bound. They are expressions (§12), so
an occurrence of one in expression position is the control-transfer
form, never a variable reference. `for break in xs { f(break) }` binds
`break` and then leaves the loop instead of passing it. Object keys and
property names are unaffected (`{break: 1}` and `o.break` still work),
since neither is an expression position.

The grammar's remaining keywords are *contextual* — each is recognized
only where its own construct can begin, and is an ordinary identifier
everywhere else:

    cond  nobreak  from  with  effect  perform  handle  static  get  by

`static` and `get` are markers inside a class body and `by` is
contextual inside a range literal (`0..10 by 2`). The other seven
introduce constructs with a distinctive shape — `cond {` … `}` needs at
least one `test => body` arm, `nobreak` follows a loop body, `from`
follows an `import` — so `let with = 1` and `if handle { … }` both name
a variable. A **loop label** (`outer: for … { break outer }`, §12) is
contextual in the same way but reserves no word at all: it is recognized
only directly before a `while` / `for` and directly after a `break` /
`continue`, so the name it uses stays free for a variable. Type annotation names (`Nil`, `Bool`, `Long`, `Float`,
`String`, `Array`, `Object`, `Function`, `Any`) are not reserved
either; they are contextual and only recognized after `:` or `->`.

The parser also recognizes `let` as an optional prefix in assignments.

### Literals

* Integer: a `NUMBER` is a 64-bit signed integer (`Long`), written in
  decimal or with a radix prefix — hex `0xFF`, octal `0o755`, binary
  `0b1010` (prefix letter is case-insensitive; digits match the base).
* Digit separators: a single `_` between two digits is ignored, in every
  base and in a float's integer, fraction and exponent digits
  (`1_000_000`, `0xFF_FF`, `0b1010_0101`, `3.141_592`, `1e1_0`). A `_` that
  is doubled, trailing, or right after a radix prefix (`1__0`, `1_`,
  `0x_ff`) is a `SyntaxError`. Only literals read them: `to_long('1_000')`
  does not.
* Float: `FLOAT <- [0-9]+ '.' [0-9]+ ([eE] [-+]? [0-9]+)? / [0-9]+ [eE] [-+]? [0-9]+`
  (each digit run may hold separators).
  A literal with either a decimal point (followed by digits, not a
  bare trailing dot) or an `e`/`E` exponent is a `Float` (IEEE 754
  binary64). Examples: `1.0`, `0.5`, `-2.5` (unary minus applied to
  `2.5`), `1e-5`, `1.5e3`.
* String: `'...'` is a **raw** string — every character between the
  quotes is taken literally, including backslashes. There is no escape
  syntax, no interpolation, and apostrophes inside are not expressible
  (use a backtick string `` `...` `` for raw content containing `'`).
* Interpolated string: `"...{expr}..."`. `{expr}` embeds any expression.
  Recognized escape sequences: `\n` `\r` `\t` `\\` `\"` `\{` (use `\{`
  to embed a literal `{` without starting an interpolation; raw `}` is
  fine since it's only special as the interpolation terminator),
  `\xHH` (exactly two hex digits → one raw byte, `0x00`–`0xFF`), `\uXXXX`
  (exactly four hex digits → a BMP Unicode scalar value, UTF-8 encoded),
  and `\UXXXXXXXX` (exactly eight hex digits → a Unicode scalar value,
  UTF-8 encoded; the only form that reaches beyond the BMP). Both reject
  values above `U+10FFFF` and the surrogate range. Any other `\X` is a
  `SyntaxError` naming the escape and its line: `"\0"` is not the byte 0
  (that is `"\x00"`), and `"\d"` is not a regex class. A backslash is
  `\\`, or the string goes in single quotes, which take every character
  as written: `'\d+'`.
* Boolean: `true`, `false`.
* Nil: `nil`.

**Trailing comma.** A single trailing comma is allowed after the last
element of an array `[1, 2,]`, object `{a: 1,}` (shorthand too: `{x,}` is
`{x}`), tuple `(1, 2,)`, argument list `f(1, 2,)`, parameter list
`fn g(a, b,)`, lambda params `|a, b,|`, destructuring pattern
`let [a, b,] = …`, constructor pattern `Rect(w, h,) => …` and export list
`export {a, b,}` (cleaner diffs, and reordering without touching the
neighbours). A leading or doubled comma is still a syntax error. The comma
means something only in `(x,)`, where it makes a one-element tuple.

### Operators and punctuation

    ==  !=  <=  <  >=  >        # comparison
    is  !is                     # type test (`x is Long | Float`, §13)
    +  -  *  /  %  **           # arithmetic (`**` exponentiation); `+` also concatenates strings and Arrays
    @                           # matmul (user-defined via `__matmul__`)
    |  &  ^  <<  >>  >>>  ~     # bitwise or / and / xor / shifts / complement (Long only)
    !                           # logical not
    &&  ||                      # logical and/or (short-circuit)
    ??                          # nil coalesce (lower precedence than ||)
    ?.  ?[ ]                    # optional chaining / optional index
    ? :                         # ternary conditional `c ? a : b` (right-assoc)
    !!                          # non-null assertion (postfix)
    ..  ..=                     # range literals (exclusive / inclusive)
    =                           # assignment
    +=  -=  *=  /=  %=  **=  @= # compound assignment
    &=  |=  ^=  <<=  >>=  >>>=  # compound assignment (bitwise)
    ??=                         # nil-coalescing assignment
    =>                          # match arm separator
    ->                          # return type
    ...                         # rest pattern
    |                           # or-pattern separator
    :                           # type annotation
    ( )  [ ]  { }               # grouping / container delimiters
    ,  ;                        # separators
    .                           # member access

### Statement separators

Statements are separated by `;` or by a line terminator. Empty lines
between statements are fine.

---

## 3. Grammar

The full PEG grammar is one source of truth, which the parser loads
verbatim. Its top-level rules:

    PROGRAM     <- STATEMENTS
    STATEMENTS  <- (STATEMENT ((';' / newline) STATEMENT?)*)?
    STATEMENT   <- DEBUGGER / RETURN / THROW / YIELD_FROM / YIELD / BREAK
                 / CONTINUE / DEFER / IMPORT_STMT / EXPORT_STMT
                 / EFFECT_FN_DECL / MULTIFN_DECL / ENUM_DECL / CLASS_DECL
                 / TRAIT_DECL / LEXICAL_SCOPE / EXPRESSION
    EXPRESSION  <- DESTRUCTURE_ASSIGN / PLACE_ASSIGN / ASSIGNMENT / TRY
                 / CONDITIONAL
    ASSIGNMENT  <- LET MUTABLE PRIMARY (ARGUMENTS / INDEX / DOT)*
                   TYPE_ANNOTATION? ASSIGN_OP EXPRESSION
    CALL        <- PRIMARY (ARGUMENTS / INDEX / SAFE_DOT / SAFE_INDEX
                            / DOT / NONNULL)*
    PRIMARY     <- WHILE / FOR / IF / MATCH / COND / HANDLE / PERFORM
                 / RETURN / THROW / BREAK / CONTINUE
                 / FUNCTION / LAMBDA / OBJECT / SET / ARRAY / NIL
                 / BOOLEAN / FLOAT / NUMBER / REGEX_LIT / IDENTIFIER
                 / TRIPLE_STRING / STRING / RAW_STRING
                 / INTERPOLATED_STRING / TUPLE / '(' EXPRESSION ')'

Statements are the constructs that may not appear in expression
position: the declaration forms, `yield` / `yield from`, `defer`, and the
module forms. Everything else — including `if`, `while`, `for`, `match`,
`cond`, `handle` and `perform` — is a `PRIMARY`, which is what makes
them usable as values (§7).

The four **diverging** forms — `return`, `throw`, `break`, `continue` —
are `PRIMARY` too, so they may sit wherever an expression may. They never
produce a value; reaching one transfers control instead, so there is
nothing for the surrounding expression to consume (§12).

### Operator precedence

From lowest to highest. Below item 1 sit assignment (`=`, lowest), then the
ternary `c ? a : b` (right-associative — `a ? b : c ? d : e` is
`a ? b : (c ? d : e)`), then `??`; so `a ?? b ? c : d` is `(a ?? b) ? c : d`
and `x = c ? a : b` is `x = (c ? a : b)`.

1. `||`
2. `&&`
3. `==`, `!=`, `<`, `<=`, `>`, `>=`, and the type test `is` / `!is` (§13;
   it does not chain with the comparisons)
4. The pipe `|>` (left-associative; below it, the bitwise and range
   operators)
5. Binary `+`, `-`
6. Binary `*`, `/`, `%`, `@` (matmul)
7. Unary `+`, `-`, `!`, `~` (right-associative)
8. `**` (right-associative). Binds tighter than a unary prefix —
   `-2**2 == -4` — but the RHS of `**` itself accepts one, so
   `2 ** -1 == 0.5` and `2 ** -3 ** 2 == 0.00195…` both parse.
9. Call / index / dot (`x(...)`, `x[i]`, `x.k`) — left-associative

**The pipe.** `a |> f(b)` is `(a).f(b)`: the same call, a method of the
value first and then a free function taking it first (UFCS), but with the
precedence of item 4, so a chain goes on after an operator without
parentheses. Its right side is a name and its arguments, which a postfix
chain may follow (`a |> f(b).g()` is `(a).f(b).g()`); anything else there,
`a |> f` or `a |> f() * 2`, is a `SyntaxError`. A `|>` may start the next
line. Write `.` while the receiver is one term, and `|>` to go on after an
operator:

```culebra
let scaled = [3, 1, 2].sorted() |> map(|x| x * 10)
println(scaled)  # => [10, 20, 30]
let total = 1 + 2 |> to_string()
println(total)  # => 3
let label = [1, 2, 3].size() * 2
  |> to_string()
println(label)  # => 6
```

A lambda's parameter default cannot hold a bare `|>` (as it cannot hold a
bare `|`): wrap it in parentheses.

A unary prefix binds tighter than `*`, so `-a * b` is `(-a) * b`. For
numbers the two readings agree, but a type defining `__neg__` and
`__mul__` sees which one runs first:

```culebra
class N {
  new(v) {
    self.v = v
  }
  __neg__() {
    println('neg')
    N(-self.v)
  }
  __mul__(o) {
    println('mul')
    N(self.v * o.v)
  }
}
_ = -N(2) * N(3)
# => |
# neg
# mul
```

`=` is right-associative but appears only in `ASSIGNMENT`, not as a
general expression operator.

### Expression-oriented syntax

Most constructs are expressions that yield a value:

* `if { a } else { b }` yields the taken branch's value.
* `match x { ... }` yields the matching arm's body value (or `nil`).
* `cond { test => a, _ => b }` yields the body of the first truthy
  `test`, or `nil` if none match (see [`cond`](#cond)).
* `while` always yields `nil`.
* A block `{ ... }` in statement position is a `LEXICAL_SCOPE` and
  yields `nil`; in expression position `{` starts an `OBJECT` literal.
* The last expression evaluated in a sequence is the sequence's value.

---

## 4. Types

These are the built-in value types. `type_of` also answers `'Range'`,
`'Class'` and the class name of an instance, so its set of names is open
(§19):

| Type         | Description                                                                          |
|--------------|--------------------------------------------------------------------------------------|
| `Nil`        | Single value `nil`                                                                   |
| `Bool`       | `true` or `false`                                                                    |
| `Long`       | 64-bit signed integer                                                                |
| `Float`      | IEEE 754 binary64 (double precision)                                                 |
| `String`     | Immutable heap-allocated byte string                                                 |
| `StringView` | Immutable zero-copy borrow of another string's bytes, produced by `slice` / `split` / `view`; a `String` in its other representation (§18.1) |
| `Array`      | Mutable ordered collection of values                                                 |
| `Object`     | Mutable map of hashable keys to values (String keys go through a fast shape path)    |
| `Function`   | Closure (function pointer + captures)                                                |
| `Tensor`     | N-dimensional numeric tensor with a lazy graph evaluated on CPU or GPU (see [stdlib §8](stdlib.md#8-tensor)) |
| `Tuple`      | Immutable, hashable sequence (`(1, 2)`) — usable as an Object/Set key                |
| `Set`        | Insertion-ordered collection of unique hashable values (`Set(1, 2, 3)`)              |

Classes, enum variants, modules, iterators, and stdlib namespaces are
all `Object`s. `type_of` reports `'Object'` for a module, an iterator and
a namespace, the class's own name for a class instance, and the variant's
name for an enum variant (§19).

Arithmetic between `Long` and `Float` promotes the `Long` operand to
`Float` automatically — see §7. Comparison mixes the two by value
without that promotion, which past 2^53 would land two different
`Long`s on one `Float`. Outside that numeric pair there is no
implicit conversion between types, and
arithmetic, comparison, or boolean operators given the wrong kind of
value raise `TypeError` (see §15).

`Any` is only valid in type annotations and matches any value.

**Both engines**: `Float` is fully supported on the VM and the LLVM
ORC JIT. Long-only code paths keep their existing inline integer
codegen under `--jit`; Float values take a narrow Long↔Float
promotion slow path with bit-for-bit identical semantics.

---

## 5. Values and identity

* `Nil`, `Bool`, `Long`, and `Float` are value types: they are
  compared and copied by value. `==` compares by the underlying data.
* `String`, `Array`, `Object`, and `Function` are reference types:
  variables hold a reference to a heap-allocated object. Assignment
  and passing copy the reference, not the object. Mutation through
  one variable is visible through another that refers to the same
  object.

`==` on reference types:

* `String`: compares by contents.
* `Array`, `Object`, `Tuple`, `Set`: compare by **value** (structural,
  recursing through elements). Each pair of elements is compared by
  `==` itself, so an element's own `__eq__` / `eq` (*Operator
  overloading*) decides for it at any depth — `[a] == [b]` whenever
  `a == b`. What is matched as a **key** — a `Set`'s members, an
  `Object`'s non-`String` keys — is matched as a lookup matches it
  instead, by `hash` and `eq`: that step reads no `__eq__` and crosses
  no types, so `Set(1, 7) == Set(1.0, 7)` is false where `[1, 7] ==
  [1.0, 7]` is true. Only `Function` and `Tensor` compare by reference
  identity. (Value equality does not make arrays hashable — they still
  can't be Object/Set keys.)

To ask whether two names hold one object rather than equal ones, use
`same(a, b)` (§19): it calls no `__eq__`.

Cross-type numeric equality: `Long` and `Float` compare by numeric
value. `1 == 1.0`, `0 == 0.0`. `NaN` compares unequal to everything
including itself.

Ordering (`<`, `<=`, `>`, `>=`) is defined for:

* `Long`, `Float`, and `Bool` — numeric ordering (booleans order
  `false` < `true`; `Long` and `Float` mix by value, exactly, so
  ordering and `==` agree about every pair).
* `String` and `StringView` — lexicographic byte ordering, across the two
  as within one.
* `Tuple` — pair by pair: the first pair that is not `==` decides, and
  two Tuples with no such pair are equal (`(1, 2) < (1, 3)`,
  `(1, 2) <= (1, 2)`). The two must have the same length — a shorter
  Tuple is not a smaller one, so `(1, 2) < (1, 2, 3)` raises
  `TypeError`. See *Tuples*.
* `Nil` — `nil` compares equal to `nil` and always returns `false`
  for ordering comparisons.
* An `Object` whose class defines `__lt__` or `cmp` — see
  *Trait-method fallback*.
* Two `desc(x)` values — as their `x`s order, the other way round
  (§19).

Ordering values of different types (outside the numeric pair and the
two string flavors) raises
`TypeError`, and so does ordering two `Array`s, `Set`s, or `Object`s
with neither method.

This one rule is what everything that orders uses: the four operators,
`sort` / `sorted`, the keys of `sort_by` / `sorted_by`, `min` / `max`
and the keys of `min_by` / `max_by`, and the fields of a derived `cmp`.

---

## 6. Variables and scope

### Declaration and assignment

    x = 10           # bare assignment
    let y = 20       # let binding (immutable)
    mut z = 30       # mut binding (mutable)
    let mut w = 40   # equivalent to `mut w = 40`
    let {name, age} = person           # object destructure (shorthand)
    let {name: nm, age: a} = person    # rename / value-match per entry
    let {user: {name}} = req           # nested destructure
    let [a, b, ...rest] = xs           # array destructure (rest allowed)
    let (x, y) = pair                  # tuple destructure
    let mut {x, y} = point             # destructure with mutable bindings

Assignment with a simple identifier LHS is handled as follows:

* If `let` or `mut` is present, a new binding is created in the current
  scope. It is a compile-time error to shadow a variable captured from
  an enclosing function (see "Shadow prohibition" below).
* Without `let`/`mut`, bare `x = v` searches the scope chain:
  * If `x` exists in any visible scope (including outer closures and
    the global scope), that binding is reassigned. This may update
    captured variables in outer scopes (see §11). This is the
    mechanism by which closure-based objects mutate their state.
  * Otherwise a new (immutable) binding is created in the innermost
    scope: the block, loop body, match arm or `if` / `cond` / `?:` arm the
    assignment is written in. A binding made in an arm ends with the arm
    and is not visible after the `if`; to get a value out, bind the value
    of the `if` itself (`x = if c { 1 } else { 2 }`, or
    `(a, b) = if c { (1, 2) } else { (3, 4) }` for two names).

### Compound assignment

Twelve compound-assignment operators rewrite `LHS OP= RHS` as
`LHS = LHS OP RHS`, with the side-effect that the LHS is evaluated
exactly once. They cannot be combined with `let` or `mut` (compound
assignment only updates an existing binding):

    x += 1     # x = x + 1
    x -= y     # x = x - y
    x *= 2
    x /= 3
    x %= 5
    x **= 2
    x @= M     # matrix multiply (via Tensor / __matmul__)
    x &= MASK  # the bitwise five are Long-only, like their operators
    x |= FLAG
    x ^= 1
    x <<= 2
    x >>= 2
    x >>>= 7

The LHS may be an identifier, an array element (`a[i]`), or an object
property (`o.x`). Index expressions and property names are evaluated
exactly once. Compound assignment to an undefined name is an error.

    a[next_idx()] += 1   # next_idx() is called once
    o.count += delta
    bogus += 1           # error: compound assignment on undefined name

**Tensor interaction (in-place writes).** When the LHS is a Tensor
that owns its storage and the result fits the LHS's shape, `+=`, `-=`,
`*=`, `/=`, and `**=` write the result back into the existing buffer
instead of allocating a fresh Tensor. (`%=` has no Tensor semantics
and `@=` changes the output shape, so neither is in-place.) Other references to the same
Tensor see the update:

    mut W = Tensor.randn('f32', 1024, 256)
    let alias = W
    W -= grad * lr   # mutates W's buffer
    Tensor.eval(alias)  # alias.to_array() observes the new values

`W = W - grad * lr` allocates a new Tensor every step, so for SGD-style
updates over large weight tensors `-=` is materially faster (the
per-step weight allocation goes away). When the LHS is a view, an
unevaluated graph node, or has a shape that the RHS does not broadcast
into, the runtime falls back transparently to the regular new-Tensor
path — no observable behaviour change.

### The `_` sink

`_` is a non-binding sink. In any binding form it evaluates the
right-hand side (so side effects still run) but discards the value
instead of introducing a name. The same form may therefore appear
repeatedly within one scope, and the shadow-prohibition rule below
does not apply to `_`.

    let _ = side_effect()                  # value dropped
    let _ = 1; let _ = 2                   # repeated _ in one scope is fine
    for _ in 0..n { count = count + 1 }    # body runs n times, no iter var
    fn (_, _, x) { x }                     # only the third arg is bound
    try { ... } catch _ { recover() }      # error value dropped
    let [first, _, third] = [1, 2, 3]      # array slot ignored
    let [_, ..._, last] = xs               # head and middle dropped
    match v { [a, _, c] => a + c }         # pattern slot is a sink

Reading `_` is an error — the binding never happens, so a later `_`
reference raises `undefined variable '_'`. The sink rule applies
uniformly to `let`/`mut` declarations, `for ... in`, function
parameters, `try ... catch`, and pattern slots inside destructure /
`match`. (Inside an `Object` pattern `{ _, x }` is a special case:
`_` still requires the object to carry a literal `_` key, and is not
a sink there — use a positional pattern if you want to discard.)

### Shadow prohibition

Introducing a new binding in a function is an error if a variable with
the same name, declared in an enclosing function, is visible at the place
the inner function is written (that is, the inner function could capture
it). The rule applies uniformly to every form that declares a name:

* `let` / `mut` declarations, including each name a destructuring
  pattern declares (`let (a, b) = pair`, `let {x, y} = point`,
  `let [h, ...t] = xs`)
* function parameters (`fn (name) { ... }`), including the names a
  pattern parameter binds
* `match` pattern bindings (`match v { name => ... }`), a `for`
  variable, and a `catch` variable
* the name of a nested `fn`, `class` or `enum`, and an `import`

It also covers declarations written inside a parameter's default value
or a class field's initializer. A bare `x = v` never shadows: it writes
the visible `x`, or declares a new one when none is visible.

For example:

    make_bumper = fn () {
      mut count = 0
      bump = fn () {
        mut count = 10     # error: cannot shadow outer variable 'count'
      }
      incr = fn (count) {  # error: parameter shadows captured 'count'
        count + 1
      }
      peek = fn (v) {
        match v {
          count: Long => count    # error: pattern shadows captured
        }
      }
    }

This catches a common class of bugs where a nested scope introduces
the same name as a captured variable, silently breaking the intent
to reassign the outer binding. Renaming the inner variable removes
the ambiguity.

Shadowing is *allowed* in these cases:

* **Globals and builtins** (`inspect`, `min`, or any top-level binding)
  may always be shadowed, so writing `mut min = arr[0]` in a local
  function costs nothing.
* **Block-scope shadowing within the same function** is allowed. A
  `{ ... }` block may introduce a new `let`/`mut` binding of a name
  already declared in the enclosing function body, and so may an `if` /
  `cond` / `?:` arm:

        fn () {
          a = 0
          { let a = 1; ... }   # OK: new binding scoped to the block
          if c { let a = 2 }   # OK: scoped to the arm
        }

* **A name that is not visible from the inner function** is not
  captured, so the inner function may declare it: a sibling block that
  has closed, a different `match` arm, or a loop body the inner function
  is not written in.

        fn outer() {
          { let a = 1 }                    # this `a` is gone when the block ends
          inner = fn () { let a = 2; a }   # OK: no `a` is visible here
        }

A name the enclosing function declares *later*, in a scope that
encloses the inner function, is still visible to it (a closure captures
the variable itself), so that is still an error:

    fn outer() {
      inner = fn () { let a = 2 }   # error: `a` below is visible to `inner`
      let a = 1
    }

The error is `ShadowError: cannot shadow outer variable 'a' (declared in
an enclosing function)`.

The restriction applies only at function boundaries: closure-captured
state is mutated via bare `x = v`, and a new local is declared with
`let`/`mut`.

### Mutability

Bindings are immutable by default. Reassignment without `let` to an
immutable binding raises `ImmutableError: cannot reassign 'x' (declared
without 'mut')`.

`mut` on the binding allows reassignment, but it does not make the
underlying object immutable or vice versa: you can push to an
`Array` even if the binding is immutable, since the pointer itself
is not changing.

### Scope

* Each function body introduces a new function-level scope. Parameters
  are bound there.
* A block `{ ... }` in statement position (`LEXICAL_SCOPE`) introduces
  a nested lexical scope that ends at `}`.
* A `for` and a `while` body introduce a **fresh scope per iteration**. A
  binding introduced in the body neither leaks out of the loop nor persists
  across iterations (so a bare immutable `x = …` re-declares each pass rather
  than re-assigning), and a body `defer` fires at the end of every iteration.
* `match` arms introduce a scope that covers the arm's guard and body;
  variable bindings from the pattern are visible there.
* Each arm of an `if` (the `then` body, every `else if`, the `else`), each
  `cond` arm and each arm of the ternary `c ? a : b` is a scope of its own,
  like a `{}` block. A name declared in an arm, and a `fn` written in it,
  end with the arm, and a `defer` in it fires when the arm ends. A bare
  `x = v` still writes an `x` that is visible there; only when none is does
  it declare, in the arm. The tests are not part of an arm: what a test
  declares (`else if (let m = f()) > 0`) belongs to the scope around the
  `if`. An init clause (`if mut d = f(); …`) is the scope around the whole
  `if`, so its names reach every test and every arm.
* A declaration takes effect when it runs. Until a declaration of `x` that
  shadows a visible binding has run (it comes later in the block, or sits
  in an operand that was skipped, as in `c && (let x = 2)`), `x` in the
  same function still means the binding it shadows: a read, `x = v`,
  `x += v` and `(x, y) = …` all reach that binding. A closure that reads
  `x` before then raises `NameError`.

### Assignment targets

Complex assignment targets (LHS) are supported:

    arr[0] = x              # index assignment
    obj.key = v             # property assignment (creates key if absent)

### Design note: why three-tier shadow rules

Culebra treats the three shadow axes independently:

| Scope relationship | Culebra | Typical convention |
|---|---|---|
| Across a function boundary (closure capture) | **Error** | Warning or allowed |
| Within the same function (block or arm scope) | Allowed | Warning or allowed |
| A global / builtin name | Allowed | Warning or allowed |

The three positions get different policies because each serves a
different purpose in the closure-as-object idiom:

* **Captured state is object state.** In the closure-based object
  pattern (see [`handbook.md` §9.2](handbook.md#92-the-closure-based-alternative)), an enclosing function's mutable
  binding is the object's private field. Accidentally shadowing it —
  typically by writing `mut x = ...` intending a new local — silently
  breaks the object. Making this a compile-time error is worth the
  small restriction.
* **Block scope is a computation staging area.** Inside a single
  function, a `{ ... }` block is a local calculation region.
  Rebinding a name there (`let a = transform(a)`) is a common,
  intentional pattern, not a bug. No reason to restrict it.
* **Globals form a shared vocabulary.** Builtins (`inspect`, `to_string`,
  `Math`, `IO`) and top-level names are understood to be ambient. Locals
  like `mut min = arr[0]` are an ergonomic idiom, not a confusion
  risk. Requiring renames would be friction without safety gain.

The effect is that the rule catches the bug class it is designed to
catch — confusion between "new local" and "outer reassignment" —
without interfering with the two situations where shadowing is
natural.

---

## 7. Expressions

### Arithmetic

`+`, `-`, `*`, `/`, `%`, `**` take two numeric operands (`Long` or
`Float`); a non-numeric operand raises `TypeError`.

* **Both `Long` → `Long`.** Integer arithmetic; division and modulo
  truncate toward zero (not floored, so the sign of the operands does
  not change the direction).
  `7 / 2 == 3`, `-7 % 3 == -1`. Overflow wraps (no bignum).
  For the floored remainder — the one that wraps a negative index into
  `0..n` instead of leaving it negative — use
  [`Math.wrap`](stdlib.md#mathwrapx-long-n-long---long).
* **Either operand `Float` → `Float`.** The `Long` operand is
  promoted to `Float` and the operation runs in IEEE 754 binary64.
  `1 + 2.0 == 3.0`, `3 / 2.0 == 1.5`.

Division or modulo by zero raises `divide by 0 error` for both
`Long / 0` and `Float / 0.0`.

`**` (exponentiation) has a slightly richer rule:

* `Long ** non-negative Long → Long` (integer exponentiation; wraps
  on overflow). `2 ** 10 == 1024`.
* `Long ** negative Long → Float`. `2 ** -1 == 0.5`. `0 ** -1`
  raises `divide by 0 error`.
* Either operand `Float` → `Float`, correctly rounded and the same
  bits on every machine ([stdlib §1](stdlib.md#math-correctly-rounded)).
  `2.0 ** 0.5 ≈ 1.4142`.
* `**` is right-associative and binds tighter than unary minus. Its
  RHS accepts a unary prefix, so both `2 ** 3 ** 4 == 2 ** 81` and
  `2 ** -1 == 0.5` parse.

### Bitwise

`|` (or), `&` (and), `^` (xor), `<<` / `>>` / `>>>` (left /
arithmetic-right / logical-right shift), and unary `~` (complement) operate
on **two `Long` operands** (one for `~`); any non-`Long` operand raises
`TypeError`. `>>` is an arithmetic (sign-preserving) shift, matching
`Long`'s signedness; `>>>` reads the `Long` as an unsigned 64-bit number
and brings in zeros, so `-1 >>> 60 == 15` where `-1 >> 60 == -1` (Java's and
JavaScript's `>>>`, for a hash or an unsigned wire format). Shifts
wrap like the rest of `Long` arithmetic (no bignum); the shift count is
taken modulo 64 (its low 6 bits), so `1 << 64 == 1` and a negative count
wraps the same way.

    0b1100 & 0b1010   # → 8
    12 ^ 10           # → 6
    0b1010 | 0b0101   # → 15
    1 << 4            # → 16
    -16 >> 2          # → -4
    -16 >>> 60        # → 15
    ~0                # → -1
    5 & ~1            # → 4   (clear the low bit)
    READ | WRITE      # combine disjoint flag bits

Precedence: comparison `<` or `|` `<` xor `^` `<` and `&` `<` shift
`<<`/`>>`/`>>>` `<` additive `+`. So `1 << 2 + 1 == 8` (`1 << (2+1)`),
`2 & 3 ^ 1 == 3` (`(2 & 3) ^ 1`), and `1 | 2 == 3` (`(1 | 2) == 3`).
`~` binds at the unary level.

**`|` and `|...|` lambdas:** a bit-OR `|` works everywhere a normal
expression is parsed, including a lambda body (`|x| x | 1`). The one
exception is a *parameter default*, where a top-level `|` would be
ambiguous with the closing `|` of the parameter list — write it with
parentheses there: `|x = (A | B)|`. `||` remains logical-or.

### Comparison

* `==`, `!=`: any two values; see §5 for reference-type semantics
  and for numeric cross-type equality (`1 == 1.0`).
* `<`, `<=`, `>`, `>=`: same-typed operands, with two exceptions:
  `Long` and `Float` compare by numeric value (`1 < 1.5` works), and
  `String` and `StringView` by bytes, as `==` compares them. Any other
  cross-type ordering raises `TypeError`. §5 lists the types that
  order.
* **Chaining**: `a < b < c` means `(a < b) && (b < c)` — the middle
  operand `b` is evaluated once, and the chain short-circuits to `false`
  at the first failing link. Any mix of comparison
  operators chains: `0 <= i < n`, `lo < x <= hi`, `a == b == c`.

### Logical

* `!x`: requires `x` convertible to bool.
* `x && y`: evaluates `x`; if falsy returns `x`, else evaluates and
  returns `y`. Short-circuit.
* `x || y`: evaluates `x`; if truthy returns `x`, else evaluates and
  returns `y`. Short-circuit.
* `x ?? y`: returns `x` if it is not `nil`, else `y`. Short-circuit
  (RHS not evaluated when LHS is non-nil). Lower precedence than `||`.
  Chains left-associatively: `a ?? b ?? c` = `(a ?? b) ?? c`.

### Null-safe access

These operators complement `??` and the `T?` Optional type (§14) for
working with possibly-nil values.

* `a?.b` / `a?.m(...)` — **optional chaining**: if `a` is `nil` the
  whole remaining chain short-circuits to `nil` (the property read or
  method call is skipped, including its arguments). Otherwise behaves
  like `a.b` / `a.m(...)`. `a?.b.c` short-circuits the entire `.c` too;
  use `a?.b?.c` to guard each link.
* `a?[k]` — **optional index**: `nil` receiver short-circuits to `nil`,
  otherwise indexes like `a[k]` (Array / Tuple / Object).
* `expr!!` — **non-null assertion**: passes `expr` through unchanged, or
  raises `NilError` if it is `nil`. Postfix, so it chains: `a!!.b`,
  `a!![0]`.
* `a ??= b` — **nil-coalescing assignment**: assigns `b` to `a` only
  when `a` currently reads as `nil`, short-circuiting `b` otherwise (`b`
  is not evaluated on the non-nil path). The target may be a plain
  variable, `obj.key`, `obj[k]` (including a class instance's
  `__index__`/`__setindex__` fallback), or `arr[i]`. An absent Object
  key reads as `nil` for this purpose, same as a plain `obj.key` read
  (§10) — so `obj[k] ??= v` inserts `k` when it is missing, honoring the
  usual mutable-by-default rule for a runtime-inserted key (§10) and the
  existing slot's `mut` flag when the key is already present but nil. An
  Array index does not auto-extend: an out-of-range `i` still raises
  `IndexError`. Not supported on a `FixedArray`/`BoundedArray`/`SharedBuffer`
  element or a `@packable` packed field (no `nil` sentinel for a packed
  scalar), or on a `Shared.new` view (unconditionally immutable).

### Truthiness

Only `Bool`, `Long`, and `Float` are convertible to bool:

* `Bool`: itself.
* `Long`: `0` is false, all others true.
* `Float`: `0.0` (and `-0.0`) are false. Every other finite value is
  true, and `NaN` is true — truthiness asks "is this a number at all",
  not "is this a usable number".
* `Nil`, `String`, `Array`, `Object`, `Function`: **not convertible** —
  using one in a boolean context (e.g., `if s { ... }`) raises
  `TypeError`.

(This is intentionally strict. Wrap with an explicit check such as
`s != nil` or `!arr.empty()` if needed.)

### Unary

`+x` is `x` unchanged, of any type. `-x` negates a `Long` or `Float`.

### Parentheses

`(expr)` groups and does not introduce a scope.

### Method call

A method call takes the form `receiver.name(args)`. The full
resolution rules — including method/UFCS dispatch order and how
built-ins interact with user-defined properties — are specified in
§10 ("Methods and UFCS"). Operator overloading (`+`, `-`, `*`, `==`,
`@`, …) and `__str__` are also defined there.

### Evaluation order

Sub-expressions are evaluated **left-to-right in source order**.
This rule is normative on every backend; the JIT may rearrange
intermediate IR but must preserve the observable effect order.

* **Function call arguments.** `f(p1, p2, **splat, k: kv)` evaluates
  `p1`, then `p2`, then `splat`, then `kv` — exactly the order they
  appear at the call site, even when positional, `**` splat, and
  keyword arguments are interleaved.
* **Array, object, and tuple literals.** Element/property
  expressions evaluate in source order. For `{a: v1, b: v2}` it is
  `v1` then `v2`.
* **Binary operators `+`, `-`, `*`, `/`, `%`, `==`, etc.** Left
  operand first, then right operand, then the operation. An operand
  keeps the value it had when it was evaluated, even if a later operand
  rebinds its variable: with `n = 1`, `n + (n = 10)` is `11`. The same
  holds for a callee or receiver and the arguments after it.
* **`||`, `&&`, `??`.** Short-circuit at the first decisive operand
  — `||` stops at the first truthy value, `&&` at the first falsy,
  `??` at the first non-`nil`. The trailing operands are not
  evaluated.
* **Assignment `lval = rhs`.** RHS evaluates first, then the LHS
  target chain (and its final subscript key for `obj[k] = ...`),
  then the store is performed — the value is computed before the
  place it lands in is resolved.
* **Compound assignment `lval op= rhs`.** RHS evaluates first; the
  LHS target chain (including any subscript key) is then evaluated
  **exactly once**, the implicit read and the store both reuse the
  same evaluated chain. Subscript keys are not re-evaluated.
* **Method call.** Receiver evaluates first, then the argument list
  in source order (as above).

When in doubt, write the expression in steps using temporaries —
the spec exists so you don't need to.

---

## 8. Strings and interpolation

### Raw string literals

    'hello'
    'C:\path\to\file'   # backslashes are literal — no escape decoding
    'a\nb'              # 4 characters: a, \, n, b

Single-quoted strings are **raw**: every character is taken verbatim
between the quotes. There are no escape sequences and no interpolation.
A literal apostrophe is the one byte a `'...'` string cannot hold — use
a backtick string (below) when the content contains `'`. Both raw and
interpolated strings may span multiple lines (a newline in the source is
part of the value), so `'\d+'` is a ready-made regex literal and
`"...\n..."` a multi-line template.

### Backtick raw string literals

    `it's`              # holds a single quote
    `say "hi"`          # holds double quotes — no escaping
    `\d{4}-\d{2}`       # regex with quantifiers, verbatim

Backtick strings (Go-style) are **raw like `'...'` but may also contain
`'`, `"`, and `{`** — every byte between the backticks is verbatim, with
no escapes and no interpolation, and they may span multiple lines. The
only byte a backtick string cannot hold is a backtick itself. They are
the cleanest form for regex patterns that mix apostrophes and braces
(e.g. a GPT-2 pre-tokenizer: `` `'s| ?\p{L}+|\s+(?!\S)` ``), where neither
`'...'` (no apostrophes) nor `"..."` (interpolates `{...}`) fits.

### Regex literals

    re'\d+'             # a compiled Regex, same as Regex.compile('\d+')
    re"\d{4}-\d{2}"     # `re` makes the body raw, so {4} is a quantifier
    re`["']\w+`         # backtick body: holds both ' and "
    re"hello"i          # trailing flags (i / m / s)
    re"^${word}$"       # ${expr} interpolation (escaped / spliced, see below)

A `re'...'` / `re"..."` / `` re`...` `` literal evaluates to a compiled
[`Regex`](stdlib.md#14-regex) value — it is exactly `Regex.compile(<body>,
<flags>)` and supports the whole Regex object API, so it chains directly:

    re'\w+'.find("  hello world").value   # => "hello"
    re"hello"i.test("HELLO")              # => true

The body is **raw regardless of the quote** — the `re` prefix turns off
escape decoding, so `\d`, `\w`, and `{n}` quantifiers pass through verbatim
and the closing quote is the only delimiter.

The one structured form is **`${expr}` interpolation**. It uses `$`, not
the bare `{` of a normal `"..."`, precisely so it cannot collide with a
`{n}` quantifier (a `$` anchor is never quantified in practice):

    let word = "a.b"
    re"^${word}$".test("a.b")             # => true
    re"^${word}$".test("axb")             # => false — the `.` is escaped

Interpolation is **type-driven and injection-safe by default**:

  - a **String** (or any non-Regex value, stringified) is *escaped*, so it
    matches **literally** — metacharacters in the value lose their meaning;
  - a compiled **`Regex`** is spliced as a non-capturing group `(?:src)`,
    so its quantifiers and alternation **compose** into the pattern (the
    engine applies any inline flags it carries to the whole match).

```
let digits = re"\d+"
re"id=${digits};".test("id=123;")         # => true — composed
```

To write a literal `$` immediately before a `{`, use `\$` (the regex
escape for a literal dollar), which also suppresses interpolation:
`re"\${2}"` matches two dollar signs. Still build a **fully dynamic**
pattern with `Regex.compile(...)`:

    let n = 4
    Regex.compile('\d{' + to_string(n) + '}')

Optional trailing flag letters (`i` case-insensitive, `m` multi-line, `s`
dot-matches-newline) follow the closing quote: `re"^b"m`. There is no
`/.../ ` form: `/` is division, and disambiguating the two needs a
stateful lexer culebra deliberately avoids. `re` is only a regex prefix
when a quote immediately follows — otherwise it is an ordinary identifier
(`let re = 5` is fine).

### Triple-quoted strings

    """multi-line
    with "quotes" and 'apostrophes' and {interpolation}"""

`"""..."""` is interpolated like `"..."` (the same `{expr}` / `{x:spec}`
forms and `\n` / `\{` escapes) but single and double quotes inside need
no escaping — only `"""` closes it. Handy for embedded LLM prompts and
snippets that contain quotes. Use `\{` for a literal open brace.

#### Block form (dedented)

When the opening `"""` is immediately followed by a newline, the string is
a *block string*. The newline after the opening `"""` and the newline before
the closing `"""` are not part of the value, and every line is dedented by
the indentation of the closing `"""`, so the literal can be indented to match
the surrounding code without that indentation leaking into the string:

    let html = """
        <html>
        </html>
        """
    # => "<html>\n</html>"

The dedent is resolved once, when the literal is built (the JIT folds a
pure-literal block into a single constant) — there is no separate runtime
`trimIndent`-style pass over an already-allocated string. Relative indentation
beyond the closing delimiter is preserved, and blank lines are normalized to
empty. A non-blank line indented less than the closing `"""`, or a closing
`"""` that does not sit on its own line, is a `SyntaxError`.

A triple string whose content begins on the opening line (including the
single-line `"""..."""` form) is *not* a block string: it is taken raw, with
no dedent, exactly as before.

### Interpolated strings

    "hello {name}"
    "sum = {a + b}"
    "nested: {if x > 0 { 'pos' } else { 'neg' }}"
    "line one\nline two"
    "literal brace: \{ and tab:\there"

A `"..."` string consists of plain text segments and `{expr}` segments.
Each expression is evaluated, converted to its display form (see below),
and concatenated with the surrounding text.

Escape sequences (in plain-text segments only):

| escape       | byte / codepoint                                                 |
| ------------ | ----------------------------------------------------------------- |
| `\n`         | newline (0x0A)                                                     |
| `\r`         | carriage return                                                    |
| `\t`         | tab                                                                |
| `\\`         | backslash                                                          |
| `\"`         | double quote                                                       |
| `\{`         | literal `{` (does not start an interpolation)                      |
| `\xHH`       | one raw byte from two hex digits (`0x00`–`0xFF`)                   |
| `\uXXXX`     | a BMP Unicode scalar value (exactly 4 hex digits), UTF-8 encoded   |
| `\UXXXXXXXX` | a Unicode scalar value (exactly 8 hex digits), UTF-8 encoded       |

`\xHH` writes a raw byte — it can produce bytes that aren't valid UTF-8
(e.g. `"\xff"`), since a `String` is a byte string. `\uXXXX` / `\UXXXXXXXX`
write a codepoint: both reject values above `U+10FFFF` and the surrogate
range `U+D800`–`U+DFFF` (not Unicode scalar values); only `\U` reaches
beyond the BMP. A `}` does not need
escaping outside of an interpolation. Any other `\X` is a
`SyntaxError` at the line it is on. An embedded NUL (`\x00` /
`\u0000`) is an ordinary byte: `size()` counts it and every String
operation preserves it — a `String` never terminates at a NUL.

### Format specs

An interpolation may carry a format spec after a colon — `{expr:spec}`.
The spec is the C++ `std::format` mini-language:
`[[fill]align][sign][#][0][width][.precision][type]`.

    "{pi:.2f}"        # → 3.14   (fixed-point, 2 decimals)
    "{5:.2f}"         # → 5.00   (a Long is coerced for a float spec)
    "{n:05}"          # → 00042  (zero-padded width)
    "{255:#x}"        # → 0xff   (hex with prefix)
    "{name:>10}"      # → right-aligned in 10 columns
    "{score:+}"       # → +42    (explicit sign)

Numeric values honor the spec's type char: a float type (`f`/`e`/`g`)
formats Longs and Floats as floating-point, an integer type
(`d`/`x`/`o`/`b`) formats as an integer. Other values format their
display string (so width / alignment apply). An invalid spec for the
value's type raises `ValueError`. `std::format` is followed exactly, so
`,` digit grouping is not supported (the `L` option does not group
either).

A spec may itself carry `{expr}` fields, so a width or a precision can be
computed rather than written out:

    "{s:>{w}}"        # right-aligned in `w` columns
    "{x:.{p}f}"       # `p` decimals
    "{x:{w}.{p}f}"    # both, in one spec

A field is an ordinary expression, evaluated where it stands (left to
right, after the value being formatted). It must be a `Long` — it is
spliced into the spec as decimal text, which is what a width or precision
is — and anything else is a `TypeError` at the field's own position. A
field means exactly what the same digits written by hand would mean, so a
width of `0` reads as the zero-pad flag rather than "no width": fine for a
number (`"{n:>{0}}"`), a `ValueError` for a string, just as `"{s:>0}"`
already is. It works anywhere an interpolation does:

```culebra
let w = 6
inspect(["a", "bb"].map(|s| "{s:>{w}}"))  # => ['     a', '    bb']
```

### Display conversion

When an expression inside `"..."` is not a `String`, its display form
is inserted:

* `Nil` → `nil`
* `Bool` → `true` or `false`
* `Long` → decimal
* `Float` → shortest round-trip decimal, always with a `.` or an
  exponent so the type is distinguishable from `Long`: `1.0`, `0.5`,
  `-2.5`, `1e-05`, `nan`, `inf`, `-inf`
* `Array` → `[v1, v2, ...]` with each element's `inspect` form (strings
  in brackets are quoted, e.g. `['hi']`)
* `Object` → `{key: val, mut key2: val2, ...}` in insertion order
* `Function` → `[function]`

String values inside `"..."` are inserted verbatim (no quotes); this
is the one place display differs from `inspect`.

Cyclic data (`a.c = a`) displays as `{...}` / `[...]` to avoid
infinite recursion.

### Concatenation

The `+` operator joins two strings into a new `String`:

    'foo' + 'bar'              # 'foobar'
    'a' + 'b' + 'c'            # 'abc'

`+=` rebinds the variable / element / field to the joined result.
Strings are immutable and shared without a count of their holders, so
nothing is appended in place: every `+=` copies the whole left side.

    let mut s = 'a'
    s += 'b'                   # s is now 'ab'

A String built by `+=` in a loop therefore costs time quadratic in its
length: four times the appends take sixteen times as long, where
CPython and JavaScript engines make the same loop linear. Push the
pieces to an Array and `join('')` once, or interpolate a fixed number
of them (`"{a}{b}{c}"`).

Both operands must be a `String` or `StringView`; the result is always
an owned `String`. Concatenating a string with a non-string (`'n: ' + 1`)
is a `TypeError` — use interpolation (`"n: {1}"`) or `to_string` to mix
types.

Arrays concatenate the same way (§9); no other type does.

---

## 9. Arrays

### Construction

    []                       # empty array
    [1, 2, 3]                # three elements
    [1, 2, 3](5, 0)          # 5-element array: [1, 2, 3, 0, 0]
    [](5, nil)               # 5-element array of nils
    [1](10, 0)               # [1, 0, 0, 0, 0, 0, 0, 0, 0, 0]

The optional `(count, default)` tail first fills the array to `count`
elements with `default`, then overwrites the first positions with any
literal values. Only the default form is available; omit `default` to
get `nil` fill. A negative `count` raises `ValueError`, and so does one
too large to allocate (`array size is too large`).

**Spread.** A `...iterable` element splices another collection's
elements into the literal:

    [0, ...a, 4]             # → [0, <a's elements>, 4]
    [...a, ...b]             # concatenate

Spread sources are `Array`, `Tuple`, and `Set` (a non-iterable raises
`TypeError`).

**Concatenation.** `+` joins two Arrays into a new one, the same way it
joins two Strings (§8). Spread is the more general form — it takes
`Tuple` / `Set` sources and can splice into the middle of a literal —
while `+` reads better for the plain two-Array case and chains:

    a + b                    # new Array; a and b unchanged
    a += b                   # rebinds a to the concatenation
    [...a, ...b]             # same result as a + b

The copy is shallow: elements are shared with the operands, as with
`slice`. To append in place instead of building a new Array, use
`a.extend(b)` (§18.2).

### Access and mutation

    arr[i]            # index access, negative indices count from end
    arr[-1]           # last element
    arr[i] = v        # set; element must already exist (no auto-extend)
    arr[-1] = v       # set the last element: a store counts from the end too
    arr.size()        # element count (Long)
    arr.push(x)       # append to end, returns nil

`arr[i]` out of range raises `index out of range`.

### Slicing

A range index (`seq[a..b]`, `seq[a..=b]`) returns a sub-sequence instead
of a single element. `..` is end-exclusive, `..=` end-inclusive; either
endpoint may be negative (counted from the end). Either endpoint may also
be **omitted** — an open start defaults to `0`, an open end to the
sequence length: `xs[2..]` drops the first two, `xs[..3]` keeps the first
three, `xs[..]` copies the whole sequence. Out-of-range endpoints
**clamp**, and a start past the end yields an empty result, so slicing
never raises on bounds. An endpoint is an index, so it must be a `Long`:
a range with a `Float` endpoint raises `TypeError` as a slice.

Arrays return a **shallow copy** — the slice's spine is independent of
the source, but elements are shared (a reference-semantic array sliced
into a view would alias surprisingly, so copy is the safe default). For
a zero-copy lazy window over a large array, use the iterator instead
(`xs.iter().skip(a)`). Strings return a **byte-unit view** (Go-style
byte indexing; a slice that lands mid-codepoint keeps the raw bytes).
Tuples return a tuple.

A range is a **first-class value** (`let r = 1..3`) — store it, pass it
to a function, and use it to subscript later (`xs[r]`). A range bounded
by two `Long` endpoints is also iterable (`for i in 1..4`); an unbounded
one (`2..`) has no iteration end and raises if iterated.

```culebra
let xs = [10, 20, 30, 40, 50]
inspect(xs[1..3])    # => [20, 30]
inspect(xs[1..=3])   # => [20, 30, 40]
inspect(xs[-3..-1])  # => [30, 40]
inspect(xs[2..])     # => [30, 40, 50]
inspect(xs[..3])     # => [10, 20, 30]
```

```culebra
let xs = [10, 20, 30, 40, 50]
inspect(xs[1..100])  # => [20, 30, 40, 50]
inspect(xs[3..1])    # => []
let r = 1..3
inspect(xs[r])  # => [20, 30]
```

```culebra
# Shallow copy: mutating the source does not touch the slice.
mut xs = [10, 20, 30]
let s = xs[0..2]
xs[0] = 99
inspect(s)  # => [10, 20]
```

```culebra
inspect("hello"[1..3])   # => 'el'
inspect("hello"[1..=3])  # => 'ell'
```

### Equality and ordering

Arrays compare by **value** (structural): `[1, 2] == [1, 2]` is true,
recursing through nested elements. Tuples, Sets, and
Objects are likewise value-equal; only `Function` and `Tensor` keep
reference identity. (Arrays remain *unhashable* — value equality does
not make them usable as Object/Set keys.) Ordering operators (`<` etc.)
are not defined on arrays.

---

## 10. Objects

### Construction

    {}                                     # empty object
    {name: 'alice', age: 30}               # two properties
    {mut counter: 0, name: 'x'}            # explicit mut on a property
    {name, age}                            # shorthand — same as {name: name, age: age}

Property order in the source is irrelevant for equality or access,
but the order is preserved for display and iteration: keys come back
in the order they were first written.

The shorthand form `{x}` is equivalent to `{x: x}`: it reuses the
identifier as both key and value, looking up `x` in the current scope.
`mut` is allowed (`{mut n}`), which declares the property mutable while
the value still comes from the binding `n`.

**Spread / merge.** A `...obj` member copies another Object's entries
in; later keys win, so it doubles as config override:

    {...defaults, ...overrides}             # merge (overrides win)
    {...base, port: 8080}                   # override one field

Merged entries are mutable. Spreading a non-Object raises `TypeError`.

### Display conventions

The default formatter (used when an Object has no `__str__`) prefixes a
value with the class that built it. So a class-sugar instance with fields
`x`, `y` displays as `Point {mut x: 3, mut y: 4}`. A plain Object has no
class and displays as `{...}`, whatever its fields are named — a `class`
field is an ordinary property and appears in the list like any other.

### Enumeration

`keys()`, `size()`, `to_string()`, `for k, v in obj`, spread (`{...obj}`)
and `JSON.stringify` all enumerate the same set: the object's own
entries, in insertion order. For a class-sugar instance that is the
declared fields in declaration order, then the ones the constructor and
methods set with `self.x = y`. Neither the class name nor the methods are
own entries — both live on one per-class meta every instance delegates to
(see §25) — so neither appears. A spread of an instance therefore copies
its fields into a plain Object, which is not an instance of anything:

    class P { new() { self.a = 1 }  m() { 2 } }
    let p = P()
    p.keys()                  # ['a']
    p.size()                  # 1
    p.to_string()             # 'P {mut a: 1}'  (class hoisted to the prefix)
    JSON.stringify(p)         # '{"a":1}'
    {...p}.keys()             # ['a'] — a plain Object, no methods

`has(key)` is the exception: it answers the *lookup* question, so it also
sees class methods — but not dict builtins:

    p.has('m')                # true  — a class method
    p.has('size')             # false — a dict builtin, not an entry

The data accessors stay own-entry-only: `p.get('m', fallback)` returns
the fallback and `p['m']` raises `KeyError`. Assigning to a method name
(`p.m = 1`) creates an own field that shadows the method.

### Access and mutation

    obj.key              # read, returns nil if absent
    obj.key = v          # set (creates as mutable if absent; see below)
    obj[k]               # subscript read with a non-String key (see below)
    obj.size()           # property count (Long), includes non-String keys
    obj.has(key)         # Bool — accepts String, Long, Float, Bool, Nil, Tuple
    obj.keys()           # Array of keys in insertion order (interleaved)
    obj.remove(key)      # remove the entry for `key` (any hashable key); no-op if absent

`size()`, `empty()` and `presence()` are for containers. An iterator (a
generator and `range(n)` included) and a Range are Objects too, but their
properties are protocol slots, not elements, so these three names are a method
miss on them (`TypeError: ... 'size' is not a method of Iterator`); `it.count()`
walks and consumes the sequence, `it.collect().size()` keeps the elements.
"Iterator" here is the protocol's own shape, an own or inherited `next` that is
a function (§18.5), so a class with a `next()` method is one as well unless it
defines its own `size`; a free function `size(o)` answers for these receivers
through UFCS.

Assigning to an *existing* property that was declared without `mut`
raises `immutable property 'key'`. A property created at
runtime by `obj.key = v` (or `obj[k] = v`, `get_or_put`, `to_object`,
`group_by`) is mutable by default — the same rule the `{...spread}`
merge already uses ("merged entries are mutable"). Only an Object
*literal*'s own keys are immutable by default (`{key: v}`; `mut key: v`
opts a literal key in — see Construction, above).

Dot-form names (`obj.key`) are identifiers (`[A-Za-z_][A-Za-z0-9_]*`)
that go through the fast shape path. Non-identifier keys reach the
subscript path below.

A key may also be a **string literal** — `'...'`, a backtick string, or a
`"..."` with no interpolation — which is how you write keys that aren't
identifiers (hyphens, spaces, etc.):

    let headers = {"User-Agent": "curl", "X-Trace-Id": id}
    headers["User-Agent"]    # read non-identifier keys with [ ]

A key must be a compile-time constant, so an *interpolating* `"...{x}..."`
is a SyntaxError; build a dynamic key with `o[k] = v` instead.

### Non-String keys

In addition to String keys (`{name: 'alice'}`), Object literals accept
`Long`, `Float`, `Bool`, `Nil`, and `Tuple` keys:

    let grid = {(0, 0): 'origin', (1, 0): 'east'}
    let by_id = {1: 'one', 2: 'two', 3.14: 'pi'}
    let by_nil = {nil: 'unknown'}

Non-String keys live in a sidecar map and are read with `obj[k]`:

    grid[(0, 0)]   # 'origin'
    by_id[1]       # 'one'

A key that cannot be hashed — an Array, a Set, a Function, an Object
without `hash()` — raises `TypeError` wherever a key is looked up
(`obj[k]`, `has`, `get`, `get_or_put`, `remove`), whatever the Object
holds. A class's `__index__` still receives such a key on a read.

Key identity is type-strict, a relation of its own beside the `==`
operator. Keys of different types are never the same key, so
`1`, `1.0`, and `true` are three distinct keys even though `1 == 1.0`
holds for the `==` operator. In the other direction, `NaN` is one key
(a second write under it replaces the first, and it can be read and
removed) even though `NaN == NaN` is false. `0.0` and `-0.0` are one key,
as they are equal under `==`. A String key is all of its bytes, a NUL
included, so two that differ only after one are two keys. A Set's members
and `distinct()` follow the same rule. A literal
that *repeats* a key keeps the
last write —
`{1: 'a', 1: 'b'}` is `{1: 'b'}` — the same last-wins rule a literal
always uses for a duplicated key, including String keys.

String and non-String keys share a single insertion-order record, so
`to_string` renders mixed-key Objects with the keys interleaved in
their actual write order.

### Subscript assignment

`obj[k] = v` writes any hashable key — `Long`, `Float`, `Bool`, `Nil`,
`Tuple`, an enum variant, or a runtime `String`:

    mut bag = {}
    let k = 'alpha'
    bag[k]     = 1                  # runtime String key
    bag[42]    = 'long'
    bag[(1,2)] = 'tuple'
    inspect(bag[k])                    # 1
    inspect(bag[(1,2)])                # 'tuple'

String keys unify with the shape-based `obj.foo` path — both forms
reach the same slot:

    mut o = {}
    o['x'] = 1
    inspect(o.x)                       # 1
    o.y = 2
    inspect(o['y'])                    # 2

A key created at runtime is mutable, so writing it again succeeds
(unlike a same-named Object *literal* key, which stays immutable
without an explicit `mut`):

    mut tally = {}
    for w in ['a', 'b', 'a'] {
      tally[w] ??= 0    # insert 0 on the first sighting (§7, nil-coalescing assignment)
      tally[w] += 1
    }
    inspect(tally)                      # {mut a: 2, mut b: 1}

Existing slots honor their `mut` flag, regardless of which form the
write uses; `obj[k] = v` on an immutable slot raises `ImmutableError`.
Non-String keys live in a sidecar map. Compound forms (`obj[k] += v`)
update the slot in place and require the key to already exist
(`KeyError` otherwise) and the slot to be mutable.

An Object built this way is a dictionary and performs like one: insert
and read stay O(1) as it grows, whatever the key type, and a delete is
O(n), since the entries after it keep their order.

How an Object is stored can change as it grows; what it does cannot.
An Object starts in a fixed-slot layout, which every Object with the
same keys in the same order shares and which is kept for the life of
the process. A plain Object leaves it for a hash table of its own once
it grows past 64 keys, once a key is removed from it, or when a key
from data would need a layout no Object has had before and the process
has already made 8,192 such layouts. A key comes from data when the
program computes it rather than spells it: a subscript store
(`o[k] = v`, a literal `k` included), a spread, `get_or_put`,
`to_object`, `group_by`, `JSON.parse` and the other parsers. A name
written as `o.name = v`, in an Object literal or as a class field is never
held to that limit, and a class instance keeps its layout however many
keys it gets. An `Http.server` handler's `req.query`, `req.headers` and
`req.params`, whose keys the client chooses, are hash tables from the
start. `GC.stat().shapes` counts the layouts made so far.


### Methods and UFCS

A method call `receiver.name(args)` resolves in this order:

0. If `receiver` is a built-in namespace (`IO`, `Math`, …), only its own
   members resolve — see [Namespaces are closed](#namespaces-are-closed)
   below. UFCS is off for such a receiver.
1. If `receiver` exposes a property or built-in method named `name`,
   invoke it. For `Object` / `Array`, user-defined properties win
   over built-ins; built-ins fill in otherwise. String methods are
   the only choice for `String` receivers. A default implementation from
   a trait the receiver's class conforms to (§14) counts as one of its
   methods here, so it resolves at this step rather than falling
   through to UFCS. When the resolved value is a `Function`, `self`
   is bound to `receiver` for the duration of the call, unless the
   function was written inside a method and keeps that method's `self`
   (below).
2. Otherwise, if a free function named `name` is visible in the
   enclosing scope **and its first parameter accepts `receiver`**, call
   it with `receiver` as the first argument and the remaining arguments
   as-is. This is **Uniform Function Call Syntax (UFCS)**, matching the
   D / Nim convention. See
   [The first parameter decides](#the-first-parameter-decides) below.
3. Otherwise the property lookup returns `nil`; the subsequent call
   fails with a type error.

```culebra
o = {n: 10, add: fn (x) {
  x + self.n
}}
# A receiver call binds self, so `add` reads o.n:
inspect(o.add(5))  # => 15

double = fn (x) {
  x * 2
}
42.double()  # UFCS → double(42) → 84

word_count = fn (s) {
  s.split(' ').size()
}
'hello world'.word_count()  # UFCS → 2

# Existing methods always win — a user-defined `size` is shadowed by
# the Array/Object/String built-in `size`.
size = fn (x) {
  99
}
[1, 2, 3].size()  # 3 (builtin), not 99
```

UFCS only fires when DOT is immediately followed by an argument list;
bare property access (`x.name` without `()`) never uses UFCS. A UFCS
invocation does **not** bind `self` to the receiver — the call is
semantically a free-function call with the receiver in the first
positional slot.

Two names dispatch outside the built-in tables and still follow this
order. A class instance's synthesized `parameters()` (§10) is a property
for step 1, so a global `parameters` never claims one. So is the early
release `x.drop()` (§17) of a receiver that has a release hook
(`__drop__`) and no `drop` of its own: a free `drop` in scope, or a
variable of that name, never takes the call from it. A receiver with a
`drop` of its own gets that member, and one with neither goes on to
step 2 like any other name.

#### The first parameter decides

A free function is a UFCS candidate for a receiver only when its first
parameter accepts that receiver. An unannotated first parameter accepts
everything; an annotated one accepts what the annotation would accept as
an ordinary argument (§14) — a union, a trait the receiver's class
conforms to, an enum at any of its three levels. A function with no
leading positional parameter (none at all, or only `*args`) declares
nothing to fail and stays a candidate. For a multimethod, one overload
whose first parameter accepts the receiver is enough; which overload
runs is then the ordinary dispatch over all the arguments (§20).

A function that does not accept the receiver is not there as far as the
call is concerned, so a mistyped method name does not turn into a
complaint about some unrelated function's parameter:

```culebra
# doctest: skip
let g = fn (p: Long) {}

class C {
  new() {}
  f() { self.g(0) }  # C has no `g`, and the free `g` takes a Long
}
C().f()      # TypeError: 'g' is not a method of C
7.g()        # UFCS → g(7)
```

The question is asked of the receiver alone, before any argument runs —
the other arguments are checked where they always were, by the callee's
own binder.

#### Built-in methods bind positionally

A built-in method (`Array` / `String` / `Set` / `Tuple` / dict /
iterator / `Tensor`) binds its arguments **by position**. The one name a
keyword argument may carry is a *keyword-only* parameter — one with no
positional slot at all, like `sorted`'s `reverse:`. A keyword naming an
ordinary parameter is a `TypeError`, even where that parameter exists,
and a `*` spread or a `**` splat is never accepted:

```culebra
# doctest: skip
[3, 1, 2].sorted(reverse: true)     # → [3, 2, 1]  (keyword-only)
'hello world'.truncate(8)           # → 'hello...'
'hello world'.truncate(max: 8)      # TypeError: built-in method 'truncate'
                                    # does not accept keyword arguments
```

A method that does have keyword-only parameters names them in the error,
so a misspelled keyword, or an ordinary parameter written as one, is told
which keywords the method takes:

```culebra
# doctest: skip
[2, 1].sorted_by(key: |x| x)  # TypeError: built-in method 'sorted_by' does not accept
                              # keyword argument 'key' (its keyword argument is 'reverse')
[3, 1].sorted(**{'reverse': true})  # TypeError: built-in method 'sorted' does not accept
                                    # a `**` splat (its keyword argument is 'reverse')
```

The rule is about the *callee*, not the name: a user-defined method of
the same name is an ordinary function, so `doc.truncate(max: 8)` binds
its keyword normally. It is also about a receiver that **resolves** the
name — the property is read before any argument binds, so
`[1, 2].take(n: 1)` (no `take` on `Array`) is the ordinary method miss
rather than the keyword error.

#### The argument list runs before anything binds

`x.m(a, b)` reads the property, evaluates **every** argument left to
right, and only then binds them. So a wrongly typed argument and a
method the receiver does not have are both reported *after* the whole
list has run:

```culebra
# doctest: skip
'abc'.truncate(bad(), loud())   # both run, then the `max` type error
'ab'.push(loud())               # loud() runs, then "'push' is not a method
                                # of String"
```

A missing member reads as `nil`, so a method the receiver does not have
surfaces at the call, as a `TypeError` that names the member it read and
the type of what it read it from, in `type_of`'s vocabulary. `culebra
lint` reports the same miss before the program runs wherever the receiver's
type is plain from the text (docs/tooling.md §2).

The one thing that fails earlier is a scalar receiver: `nil`, `Bool`,
`Long` and `Float` carry no members at all, so `(5).push(loud())` fails
at the property read and `loud()` never runs. The message is the same
miss (`'push' is not a method of Long`). Reading a member of a scalar
names it as well (`nil.x` is "cannot read 'x' of Nil"), and so does
setting one on anything but an Object (`[1].x = 2` is "cannot set 'x'
on Array").

#### Namespaces are closed

A built-in namespace exposes a fixed member set, so an unknown member is
a typo or a removed API rather than an extension point. Reading one
raises `AttributeError: namespace 'IO' has no member 'zzz'`, and UFCS
does not step in — a free function named `zzz` cannot fill the gap:

```culebra
# doctest: skip
zzz = fn (ns, v) {
  v
}
IO.zzz(9)         # AttributeError, not zzz(IO, 9)
Math.to_string()  # AttributeError, not to_string(Math)
```

The dict built-ins are the exception: `IO.keys()`, `Sys.has('script')`
and the rest of the `Object` table still answer, because a namespace is
an `Object`. Plain objects are unaffected — `{a: 1}.zzz(9)` is UFCS as
usual.

Writing a namespace member follows the same fixed-set rule: `Ns.zzz = v`
and `Ns.zzz ??= v` raise the identical `AttributeError` rather than
minting a phantom member (`Ns.zzz += v` already raised on a missing
property under the general compound-assignment rule below). Writing an
*existing* member follows the ordinary assignment rules for that slot —
most stdlib namespace members are registered immutable, so the common
outcome there is `ImmutableError`, not a silent overwrite:

```culebra
# doctest: skip
Math.zzz = 1   # AttributeError: namespace 'Math' has no member 'zzz'
Math.pi = 3.0  # ImmutableError: immutable property 'pi'
```

A bare read of a **built-in** method (`let m = [1, 2].map`, no parens)
is not a first-class value — it raises `TypeError: built-in method
'map' cannot be used as a value (call it, or wrap it in a lambda)`.
The reject applies only when the receiver's own built-in table carries
the name; a built-in-*named* property the receiver simply lacks reads
as `nil` like any other miss (`{a: 1}.map`, or `C.join` on a class
object whose `join` is an instance method). User-defined methods read
as bound, first-class values (see `self` below).

`self` is lexical first. A function written inside a method — a nested
`fn`, a lambda, a closure the method returns — sees the `self` of the
lexically enclosing function, walking outward as far as needed, and
keeps it however it is called: by itself, handed to a built-in like
`map`, or stored in a field of another object and called from there as
`other.f()`. A method's own `self` is the receiver its call supplied,
and so is the `self` of a function that has no enclosing `self` (one
written at the top level and attached to an object). A function written
as the value of an object-literal property (`{next: fn () { @i }}`) is
that object's method, so it too takes the receiver it is called on, and
falls back to the enclosing `self` only when called without one. Only
when neither an enclosing `self` nor a receiver exists does the read raise
`NameError: undefined variable 'self'`, exactly as any other unbound
name does, and at the point of the read rather than on entry to the
body.

```culebra
class Owner {
  run = nil
}
class Maker {
  name = 'maker'
  attach(owner) {
    owner.run = || @name
  }
}
let o = Owner()
Maker().attach(o)
inspect(o.run())  # => 'maker'

let greet = fn () {
  "hi {self.name}"
}
let a = {name: 'a', greet: greet}
inspect(a.greet())  # => 'hi a'
```

Inside a class or object-literal method, `@name` is `self.name`: the
spelling is only a shorthand, and parses to the same tree. It heads a read,
a write (`@n += 1`, `@items[i] = x`, `(@a, @b) = (@b, @a)`) or a call
(`@size()`), and it resolves `self` as above. The `@` touches the name: a
bare `@` is not `self`, and `@ name` is not `@name`. Binary `@` (matrix
product, `@=`) and a decorator `@deco` before a declaration keep their
meaning, and `@` at the start of a line never continues the line before.

Reading a function-valued property *as a value* (`let m = o.f`, no
call parens) returns a **bound method**: a fresh wrapper that carries
`o` as its `self`. The binding is permanent — attaching the wrapper to
another object and calling it as a method still runs with the original
receiver — and each read mints a new wrapper, so `o.f == o.f` is
`false`. This applies uniformly to object-literal properties, class
methods, statics, and constructors (`let mk = C.new`). An imported
module's member is the exception: it is read once, where the module is
imported, so `mod.f == mod.f` (§24, "A module's members"). Inside a body,
the implicit recursion handle `fn` keeps the receiver the call came
with: in a method-invoked frame `fn` is the bound wrapper, so
recursing through `fn(...)` or returning `fn` keeps the current
receiver. A bound method crosses an isolate with a copy of its receiver,
when the receiver can cross, except a plain function that never mentions
`self`, which crosses alone ([stdlib §12](stdlib.md#12-isolate)).

**JIT**: UFCS is supported under `--jit`. Resolution happens at
runtime: if the receiver carries a property by that name the method
path wins, otherwise the name is looked up as a free function and — if
its first parameter accepts the receiver — invoked with the receiver as
its first argument.

### `class` sugar

Closure-based objects remain the canonical OO idiom. The `class` form
is a lightweight alternative that desugars to the same runtime shape:

    class Car {
      new(mpr)  { self.miles = 0; self.mpr = mpr }
      run(n)    { self.miles = self.miles + self.mpr * n }
      total()   { self.miles }
    }
    c = Car.new(5); c.run(3); inspect(c.total())
    inspect(type_of(c))         # 'Car' — the class that built it

Semantics:

* The decl binds `Car` to a class object (`type_of(Car)` is `'Class'`)
  that carries `new`.
* `Car.new(...)` returns a fresh `Object` holding the fields the
  constructor sets. `self` is bound to that object for the duration of the
  constructor body. Neither the class name nor the methods are copied onto
  the instance: both live on a single per-class meta each instance
  delegates to, so `c.run` resolves through it and `type_of(c)` reads the
  name off it, while `c.keys()` reports only the fields (see
  *Enumeration*). An Object cannot be given a class by writing a field:
  `type_of`, `match`, a class-typed parameter and `==` all ask the meta.
* Calling the class calls its constructor: `Car(5)` is `Car.new(5)`,
  keyword arguments and all. The rule is stated over the `new` a value
  carries, not over how the value was written, so it reaches the library's
  own constructors too — `Vector2(1, 2)`, `Scene.Image(4, 4)`,
  `Channel()` — and there is no documented `.new(...)` it does not cover.
  What it does not reach is a plain `Object` with a `new` key: that stays
  inert, so a dict cannot be made callable by naming a field.
* Fields created via `self.x = y` inside constructors and methods are
  **mutable by default**. This matches the idiom of classes whose methods
  routinely mutate instance state.
* The `new` method is optional; without it the class accepts no
  arguments and returns an instance with no fields at all.
* `self` is immutable inside the constructor body. Attempting
  `self = newObj` raises `ImmutableError`. The constructor always
  returns the originally allocated
  instance — an explicit `return value` discards `value`. Identity-swap
  factories live as `static` methods (below) or as plain top-level
  functions.
* A method's parameters and return value take the same annotations as a
  `fn` (see *Return*), and they are checked the same way:
  `area() -> Float { ... }` checks the returned value on fallthrough and
  on `return`, and `c.area.return_type` reports `'Float'`. `static` and
  `get` members take them too. `new` is the exception: its result is
  always the instance, so `new(...) -> T` is a `SyntaxError`.
* Methods prefixed with `static` live on the class object itself
  (not on instances), providing class-as-namespace for factories,
  constants-as-functions, and helpers. `Shape.create(...)` resolves
  via the usual property-access mechanism; the receiver is the
  class object, not an instance, so `self` is unavailable inside
  a static body:

      class Shape {
        new ()                  { self.kind = 'unknown' }
        area ()                 { 0 }
        static circle (r)       {
          let s = Shape.new()
          s.kind = 'circle'; s.radius = r; s
        }
        static square (side)    {
          let s = Shape.new()
          s.kind = 'square'; s.side = side; s
        }
      }
      let c = Shape.circle(4)   # static factory
      let s = Shape.square(3)
      inspect(c.kind)              # 'circle'

  Static methods are not visible through instances (`c.circle(...)`
  raises `TypeError` because the instance has no `circle` property):
  a static is reached through the class, never through an instance.
* `static NAME = EXPRESSION` declares a class-level immutable constant
  (a static field), evaluated eagerly at class declaration time and
  installed as a property of the class object alongside static methods:

      class Circle {
        new (r)         { self.radius = r }
        static PI       = 3.14
        static MAX      = 100
        area ()         { self.radius * self.radius * Circle.PI }
      }
      inspect(Circle.PI)         # 3.14
      inspect(Circle.MAX)        # 100

  The value expression can be arbitrary (`static SUM = [1,2,3].sum()`),
  evaluated in the enclosing scope at class declaration time. What it
  declares is its own and ends with it: after
  `t = 0; class K { static s = (let t = 5) + 1 }`, `t` is still `0`. The
  class's own name is not bound yet at that point: a value that reads it,
  itself or through a function it calls (`static T = Circle.PI * 2`),
  raises `NameError: undefined variable 'Circle'`, as a read of any name
  whose declaration has not run does. A function kept in a static
  (`static unit = || Circle.new(1)`) runs later and names the class. Like
  static methods, static fields are immutable (`Circle.PI = 2` raises
  `ImmutableError`) and not visible through instances.
  `static NAME: Type = EXPRESSION` annotates the value's type, checked
  once at declaration time like a typed `let` (`static PI: Long = 3.14`
  raises `TypeError: static field 'PI' expects Long`). A
  static field always has a value: `static NAME: Type` alone is a
  `SyntaxError` at load time.
* `NAME = EXPRESSION` / `NAME: Type` / `NAME: Type = EXPRESSION`
  declares an **instance field** — mutable per-instance state
  initialized before the `new` body runs. The type annotation is
  optional, as everywhere else in the language:

      class Player {
        score = 0
        name:  String
        tags  = []
        best  = self.score + 10
        new (name) { self.name = name }
      }
      let p = Player.new('rocci')
      inspect(p.score)           # 0
      inspect(p.best)            # 10
      p.tags.push('bird')     # each instance gets its own Array

  Initializer semantics:

  - **Per instance**: the initializer expression runs once for every
    `C.new(...)` call — `tags: Array = []` gives each instance an
    independent Array — nothing is shared between instances.
  - **Declaration order, `self` in scope**: an initializer may read
    fields declared above it and call methods (`best` above). Reading a
    field declared *below* yields `nil` — order is meaningful.
  - **After argument binding, before the `new` body**: initializers see
    a fully bound call — an arity/type/default error on the ctor call
    fires first, with no field side effects — and the `new` body in
    turn sees every declared field. Constructor parameters are *not*
    visible inside initializers (initializers close over the class's
    defining scope, not over the constructor call); pass ctor args to
    fields explicitly with `self.x = a` in the body, or with a field
    parameter (`new(@x)`, below).
  - **Each initializer is a scope of its own**: what one declares
    (`area = (let side = 3) * side`) ends with it, and the next
    field's initializer does not see it.
  - **No `fn`**: an initializer is no function of its own, so reading
    `fn` in one is a `SyntaxError` (a function written in it has its own).
  - A typed field without an initializer (`name: String` above) takes
    its type's zero value: `0` / `0.0` / `''` / `false`; reference
    types (`Array`, `Object`, ...) default to `nil`. The untyped form
    always carries an initializer (there is no type to infer a zero
    value from).
  - Declared fields are mutable instance state, exactly like fields
    created via `self.x = y` in the constructor. A `@value` class (§21)
    is the exception: its instances freeze when `new` returns.

  A declared type is **checked on every write**, the same runtime-check
  model parameters and `let x: T` follow (§14): the field admits only
  values of its type. A **scalar** — `Float`, `Long`, `Bool`, and the
  fixed-width spellings of §21 (`Float32`, `Int32`, `Byte`, ...), each of
  which stands for one of those three — admits its own values alone. Any
  other annotation — a class, an enum, a trait, a union, an optional
  (`T?`), `String`, `Array`, `Object`, `Function` — is checked by the rule a
  parameter's is, except that `nil` always passes: it is such a field's
  zero above, so a field declared `Car` admits `nil` as `Car?` would. The
  check covers every way a value reaches the field: the declaration's own
  initializer, a literal name, a computed key, the constructor's own
  `self.x`, a native builder. That is what makes a field's type worth
  reading: a `Float` field holds a `Float` and a `Car` field a `Car` (or
  `nil`), so code that knows the class knows the field's type without
  asking. A checked field cannot be removed (`remove` is an
  `ImmutableError`), since a field that can vanish promises nothing.

  ```culebra
  class Car {
    speed: Float
    new(@speed) {}
  }
  class Garage {
    car: Car
  }
  let g = Garage()
  inspect(g.car)       # => nil
  g.car = Car(1.5)
  inspect(g.car.speed) # => 1.5
  g.car = 'a string'   # !! field 'car' expects Car
  ```

  An annotation that admits anything (`Any`, `Any?`) is unchecked, as is
  a field with no annotation at all. A `name: String` field takes a
  `StringView` (§18.1), the representation `slice`, `split`, `lines` and
  `for` over a string hand back, as every `String` annotation does, and
  refuses `42`.

  `@packable` classes (§21) additionally read a field's declared type to
  compute their fixed byte layout, and `@value` classes to check that
  every field is a scalar or another `@value` class, so both require
  typed fields (`x = 7` in either is a SyntaxError). A `@packable` field
  of any other type than a scalar is its byte layout's: its packed view
  checks a write to it, and an ordinary instance's write is not checked.
* `new(@x)` declares a **field parameter**: a `new` parameter `x` that
  also stores its argument into the field `x`, so the body carries no
  assignment for it. `@x: T` and `@x = v` give it a type and a default
  the way any parameter takes them; `@x?` makes it optional and takes
  both from the field's declaration instead:

      class Cartridge {
        prg_rom: Array
        chr_rom: Array
        chr_ram = self.chr_rom.empty() ? repeat(8192, 0) : []
        mapper_id = 0
        has_battery = false
        new(@prg_rom, @chr_rom, *, @mapper_id?, @has_battery?) {}
      }
      let c = Cartridge([0x4E, 0x45, 0x53], [], mapper_id: 4)
      inspect(c.mapper_id)       # 4
      inspect(c.has_battery)     # false — the declaration's default
      inspect(c.chr_ram.size())  # 8192 — the initializer read chr_rom

  - It is an ordinary parameter named `x`: passed as `x` by keyword,
    reported as `x` in arity and type errors, readable as `x` in later
    defaults and in the body. Positional and keyword passing, `*`, and
    the ordering rule (a required parameter cannot follow an optional
    one) apply unchanged; `@x?` counts as optional.
  - The argument is stored at the field's own place in the declaration
    order, after the arguments bound and before the `new` body, so an
    initializer declared *below* the field reads what the argument
    stored (`chr_ram` above) and one declared *above* it reads `nil`,
    as ever. The store is the checked write every other store is: a
    declared type refuses a value it does not admit.
  - `@x?` left out by the caller takes the declaration's own value, the
    initializer or the type's zero value, and the parameter `x` reads as
    that value in the body. Passing `nil` is passing a value, not leaving it
    out.
  - Naming a declared field: the declaration must carry no initializer
    unless the parameter is `@x?` (the parameter would otherwise always
    supply the value); a type on the parameter must repeat the
    declaration's; `@x?` takes neither a type nor a default of its own.
  - Naming no declared field: `@x` and `@x: T` **declare** it, in the
    class's field list at the first `new`'s place (every overload's such
    fields go there, in the order the overloads name them), with the type
    given (an untyped one starts as `nil`, has no zero value and is
    unchecked). Several `new` overloads may declare the same field so,
    spelling its type identically (an untyped `@x` included), and the
    name is held to the same uniqueness rule as a body declaration. A
    `@value` or `@packable` class holds such a field to its field rules
    (a type is required). `@x?` has no declaration to default from there
    and is a SyntaxError.
  - Only a `new` parameter list accepts the form; anywhere else it is a
    SyntaxError.
* `get NAME () { ... }` declares a **getter** — a no-parameter method
  that is invoked on a bare property read, with no call parentheses:

      class Circle {
        new (r)      { self.radius = r }
        get area ()  { self.radius * self.radius * 3.14 }
        get name ()  { "circle" }
      }
      let c = Circle.new(4)
      inspect(c.area)          # 50.24  — reads like a field
      inspect(c.area())        # 50.24  — the call spelling also works

  A getter reads `self` like any method but presents as a property, so a
  fluent chain drops its parentheses (`p.parent.name` rather than
  `p.parent().name()`). Reserve getters for pure, total, O(1) derivations
  (an inherent quality of the value); anything that does I/O or can fail
  should stay an ordinary method, so the absence of parentheses signals
  "no side effects". A getter takes
  no parameters (`get f (x)` is a syntax error), and `get` is contextual:
  a member literally named `get` (`get () { ... }`) is still an ordinary
  method. Both spellings (`obj.name` and `obj.name()`) invoke the getter
  identically on the VM, the JIT, and AOT.

  There is no setter form, and a getter's name cannot be written: an
  assignment to it (`=`, `+=`, `??=`), from outside or through `self`, is an
  `ImmutableError` whatever the getter would answer, since a field of that name would hide the getter. Write a method
  (`set_radius(r)`), and give the field a getter hands on a name of its own.

      c.area = 10              # ImmutableError
* Both engines compile classes. Instance
  construction is a small runtime call — `new` itself is a regular
  JIT closure whose captures are the method closures plus the user's
  `new` body, and a runtime helper wires them into the fresh object.
* Well-known methods like `__drop__` (§17) can be written as ordinary
  class methods. Under the JIT, methods are held on a shared per-class
  meta object via prototype delegation, but the auto-drop lookup walks
  the proto chain — `class C { __drop__() { ... } }` fires as expected
  with `self` bound to the instance.

### Operator overloading

Any `Object` (whether produced by `class` sugar or a plain literal)
can participate in arithmetic and comparison by defining special
methods. Dispatch happens at runtime: if the left operand is an
`Object` with the matching special method, it is called with the
right operand as its sole argument; otherwise the right operand may
answer (see *Reflected operators* below), and failing that the
built-in numeric path runs. **Both engines** route through the same special-method
protocol, so `Object` arithmetic compiles.
Classes defined via `class` sugar participate identically since
their instances are plain `Object`s with methods attached.

| Operator     | Special method | Reflected (on `b`) | Notes                                 |
|--------------|----------------|--------------------|---------------------------------------|
| `a + b`      | `__add__`      | `__radd__`         |                                       |
| `a - b`      | `__sub__`      | `__rsub__`         |                                       |
| `a * b`      | `__mul__`      | `__rmul__`         |                                       |
| `a / b`      | `__div__`      | `__rdiv__`         |                                       |
| `a % b`      | `__mod__`      | `__rmod__`         |                                       |
| `a ** b`     | `__pow__`      | `__rpow__`         |                                       |
| `a @ b`      | `__matmul__`   | `__rmatmul__`      | Matrix multiply (PEP 465). Same precedence as `*`. Has no built-in numeric meaning: operands with neither method raise `TypeError`. |
| `-a`         | `__neg__`      |                    | 0-arg method on `a`                   |
| `a == b`     | `__eq__`       |                    | `!=` derives by negation              |
| `a < b`      | `__lt__`       |                    | `>=` derives by negation              |
| `a <= b`     | `__le__`       |                    | If missing and `__lt__` exists, derived as `a < b or a == b`; `>` derives by negation |

Example:

    class Vec {
      new(x, y)   { self.x = x; self.y = y }
      __add__(r)  { Vec.new(self.x + r.x, self.y + r.y) }
      __mul__(r)  { Vec.new(self.x * r, self.y * r) }    # scalar
      __eq__(r)   { self.x == r.x && self.y == r.y }
    }
    a = Vec.new(1, 2)
    b = Vec.new(3, 4)
    c = (a + b) * 2           # Vec(8, 12)

**Trait-method fallback.** When a class does not define the explicit
`__eq__` / `__lt__` dunders, the comparison operators fall back to the
`Eq` and `Comparable` trait methods: `==` / `!=` route through an
`eq(other)` the class writes, and `<` / `<=` / `>` / `>=` derive from
`cmp(other)` (the canonical `Comparable` method). This is what makes a
hand-written `eq` / `cmp` class usable with operators directly —
`a == b` and `a < b` work without writing `__eq__` / `__lt__`.
Precedence is **explicit dunder > trait method > default** (structural
equality for `==`; a `TypeError` for ordering an `Object` with neither).
Routing `==` through a written `eq` also keeps the operator consistent
with the key equality used by `Object` / `Set` lookups, which asks the
same `eq`. A *derived* `eq` is not written: it only says the instances
match by their fields, so `==` compares such a class by structure — the
default — as it does an enum variant (see *Deriving methods*).

The same precedence holds for every comparison that means "equal", not
the operator alone: the elements of two containers under `==`, and the
searches `contains` and `index_of` (on an `Array`, a `Tuple`, an
iterator).

```culebra
class Account {
  new(id, note) { self.id = id; self.note = note }
  eq(o) { self.id == o.id }
  hash() { self.id }
}
let a = Account(7, 'as read from disk')
let b = Account(7, 'as typed in')
inspect(a == b)               # => true
inspect([a] == [b])           # => true
inspect({owner: a} == {owner: b})  # => true
inspect([a].contains(b))      # => true
inspect([a].index_of(b))      # => 0
```

**Subscripting.** A class instance can define `__index__(key)` and
`__setindex__(key, value)` so `obj[k]` and `obj[k] = v` delegate to it —
a user collection wrapper then subscripts like a built-in. These fire
for keys the object doesn't hold as a direct property (so named-field
access `obj["field"]` still reads the field); slicing a user type
(`obj[a..b]`) is not routed through `__index__`. The key arrives as the
value the program wrote: a substring (`obj[s[0..2]]`) is the `StringView`
it is. Both backends dispatch identically.

```culebra
class Grid {
  new() {
    self.d = [10, 20, 30]
  }
  __index__(i) {
    self.d[i]
  }
  __setindex__(i, v) {
    self.d[i] = v
  }
}
let g = Grid.new()
g[1] = 99
inspect(g[1])  # => 99
```

**Calling (`__call__`).** A class instance can define `__call__(*args)`
so `obj(args)` invokes it — the twin of `__index__`. `obj(x)` is exactly
`obj.__call__(x)`, with the instance bound as `self`. This gives the
`model(x)` idiom for layered/composable values (a model whose `__call__`
runs its sub-layers' `__call__`). Like the subscript hooks it fires only
on class instances, so a plain dict holding a `__call__` key stays an
ordinary value. Both backends dispatch identically.

```culebra
class Adder {
  new(b) {
    self.b = b
  }
  __call__(x) {
    self.b + x
  }
}
let add3 = Adder.new(3)
inspect(add3(10))           # => 13
inspect(add3.__call__(10))  # => 13
```

A class with `__call__` structurally satisfies the `Function` type, so a
callable instance is a first-class function value: pass it to a
higher-order builtin (`map` / `filter` / `reduce` / `sort_by`) or bind it
to any `Function`-annotated parameter, and it is invoked through its
`__call__`. A `Function` type pattern (§13) matches it too.

```culebra
class Scale {
  new(k) {
    self.k = k
  }
  __call__(x) {
    x * self.k
  }
}
inspect([1, 2, 3].map(Scale.new(10)))  # => [10, 20, 30]

fn apply_twice(f: Function, x) {
  f(f(x))
}
inspect(apply_twice(Scale.new(2), 5))  # => 20

let picked = match Scale.new(3) {
  f: Function => f(4),
  _ => 'not callable',
}
inspect(picked)                        # => 12
```

`__call__` accepts the full call form — positional, `*args`, and keyword
arguments — so `obj(x: 1)` binds `x` against `__call__`'s parameters like
any method call.

### Custom string representation (`__str__`)

Defining a 0-arg `__str__` method on an `Object` lets the value
supply its own display form for `inspect` / `print` / `println`, string
interpolation (`"{x}"`), and `to_string(x)`. The method must
return a `String`; anything else is a type error. `Object`s
without `__str__` use the default formatter (`{key: value, ...}`).

    class Matrix {
      new(r, c)  { self.rows = r; self.cols = c }
      __str__()  { "Matrix {self.rows}x{self.cols}" }
    }
    m = Matrix.new(2, 3)
    inspect(m)                     # Matrix 2x3
    inspect("shape: {m}")          # 'shape: Matrix 2x3'
    to_string(m)                   # 'Matrix 2x3'

The dispatch is top-level only: when `__str__` is involved inside a
nested structure (`inspect([m])`), the outer formatter's default
recursive walk still uses `str()` for each element, so the custom
form only appears for the operand passed directly to the display
hook. Deeper customization can be layered on once a concrete need
arises.

`__str__` bodies should **not** recursively invoke `inspect(self)` or
interpolate `"{self}"` — there is no built-in recursion guard, so
that form loops until the call stack is exhausted. Produce the
final string via direct property access (`self.x`) instead.

### Reflected operators

When the left operand of an arithmetic operator has no special method
for it (a `Long`, a `Float`, a `String`, or an `Object` without one),
the right operand can answer with its *reflected* method, the one in
the table's third column: `2.0 - v` calls `v.__rsub__(2.0)`. The
reflected method receives the left operand as its argument. For the
commutative `+` and `*`, a right operand with no reflected method
answers with its own method instead (auto-reflection: `2 * v` calls
`v.__mul__(2)`). In full, `a op b` is answered by the first of:

1. a Tensor on either side: the Tensor operation;
2. `a.__op__(b)`, when `a` has `__op__`;
3. `b.__rop__(a)`, when `b` has `__rop__`;
4. `b.__op__(a)`, when `op` is `+` or `*` and `b` has `__op__`;
5. the built-in operation, a `TypeError` for operands it does not take.

A method is chosen by its name alone. When `a` has `__op__` but it does
not take `b`, the operator raises what a call of it would (its
parameter's `TypeError`, or `DispatchError` when no overload takes `b`)
and `b` is not asked; a `b.__rop__` that does not take `a` raises the
same way.

```culebra
class Celsius {
  new(@deg) {}
  __sub__(o) { Celsius(@deg - o) }   # c - 5
  __rsub__(o) { Celsius(o - @deg) }  # 30 - c
  __mul__(k) { Celsius(@deg * k) }   # c * 2, and 2 * c by reflection
}
inspect((30 - Celsius(12)).deg)  # => 18
inspect((2 * Celsius(12)).deg)   # => 24
```

`-`, `/`, `%`, `**` and `@` never fall back to the right operand's own
method (`b.__sub__(a)` would compute the wrong answer). Comparisons (`<`, `<=`) have no reflected
methods: their left operand must be an `Object` with `__lt__` /
`__le__` (or `cmp`). `==` asks either side's `__eq__`.

### Auto-synthesized `parameters()`

Every class instance gains a 0-arg `parameters()` method that returns a
flat `Array` of every class-instance value reachable from its own
fields. The walker descends through `Array` elements and plain `Object`
dicts (not class instances), and collects each class instance it
encounters as a leaf without recursing into it. Skipped during the walk:
any field whose name starts with `_` (treated as private/cache state). Iteration is in insertion order on both
backends.

    class Value { new(x) { self.x = x } }
    class GPT {
      new() {
        self.layers = range(2).map(|_| {
          W: range(4).map(|_|
            range(4).map(|_| Value.new(0.0)).collect()
          ).collect()
        }).collect()
        self.wte = range(8).map(|_| Value.new(0.0)).collect()
      }
    }
    let model = GPT.new()
    model.parameters().size()    # 40 — every Value collected as a leaf

A class instance is a leaf: the walker stops at it rather than
recursing into its fields. Use plain Object dicts (not class
instances) for intermediate grouping that should be transparent to the
enumeration, and reserve class instances for the leaves you want to
treat as the actual parameters.

A user-defined `parameters` method (any property of that name) takes
precedence over the synthesized one — useful when the field walk is
not the intended enumeration. Both engines synthesize the method
through the same walker; output ordering is identical.

---

## Tuples

A `Tuple` is an immutable, fixed-arity sequence — the hashable
counterpart of `Array`. Literal syntax uses parentheses with at least
one comma so it doesn't collide with a parenthesized expression:

    let pair    = (3, 4)
    let single  = (1,)              # trailing comma marks a 1-tuple
    let triple  = (1, 'two', 3.14)

Element access is by index, same as `Array`:

    pair[0]                          # 3
    triple[-1]                       # 3.14

Equality is element-wise (and `Array` is value-equal too, so nesting
recurses):

    (1, 2) == (1, 2)                 # true
    ([1], 2) == ([1], 2)             # true  (inner Arrays are value-equal)

Ordering is pair by pair. The first pair that is not `==` decides, by
`<`'s own rule for that pair; two Tuples with no such pair are equal:

```culebra
inspect((1, 2) < (1, 3))   # => true
inspect((1, 9) < (2, 0))   # => true
inspect((1, 2) <= (1, 2))  # => true
```

Only the deciding pair is ordered, so a pair `<` refuses raises the
same `TypeError` there and nowhere else: `(1, 'a') < (1, 2)` raises
(`cannot compare String and Long`), `(1, 'a') < (2, 0)` is `true`. The
two Tuples must have the same length — a shorter one is not a smaller
one:

```culebra
(1, 2) < (1, 2, 3)  # !! cannot compare Tuple and Tuple (lengths 2 and 3)
```

That makes a Tuple the key for ordering by several things at once:

```culebra
let notes = [{bar: 2, beat: 0.0}, {bar: 1, beat: 2.5}, {bar: 1, beat: 1.0}]
let ordered = notes.sorted_by(|n| (n.bar, n.beat))
inspect(ordered.map(|n| n.beat))                   # => [1.0, 2.5, 0.0]
inspect(notes.min_by(|n| (n.bar, n.beat)).beat)    # => 1.0
```

`reverse: true` reverses the whole order. To turn one position round,
wrap it in `desc` (§19), which orders text as well as numbers, where a
minus sign orders numbers only. An `Array` does not order.

```culebra
let rows = [('b', 1), ('a', 2), ('b', 0)]
inspect(rows.sorted_by(|r| (desc(r[0]), r[1])))  # => [('b', 0), ('b', 1), ('a', 2)]
```

Tuples are hashable when their elements are, so they double as Object
and Set keys:

    let grid = {(0, 0): 'origin', (1, 0): 'east'}
    let visited = Set((0, 0), (1, 1))   # Set of Tuples

An Array becomes one with `to_tuple()`, which is how a run of values whose
count is not known until run time becomes a key: `xs.to_tuple()` hashes and
compares as the literal Tuple of the same values does.

**Spread.** A `...iterable` element splices another collection's elements
into the literal, as in an Array literal (§9) and from the same sources. The
comma is still what makes the Tuple: `(...xs,)` holds the elements of `xs`,
however many, and `(...xs)` is a syntax error.

```culebra
let point = (3, 4)
inspect((...point, 5))    # => (3, 4, 5)
inspect((0, ...[1, 2]))   # => (0, 1, 2)
inspect((...[7],))        # => (7,)
```

Iteration with `for x in t { ... }` walks the elements in order. Both
backends implement these semantics identically.

Built-in methods:

| Method        | Description                                        |
|---------------|----------------------------------------------------|
| `size()`      | Element count (`Long`)                             |
| `empty()`     | `Bool` — is `size()` zero?                         |
| `presence()`  | The tuple unchanged if non-empty, else `nil`       |
| `contains(x)` | `Bool` — is `x` an element?                        |
| `to_array()`  | Fresh `Array` with the same elements               |
| `iter()`      | Iterator yielding elements in index order          |

A Tuple also has every iterator method (§18.5) — `map`, `filter`, `any`,
`all`, `sorted`, `collect`, `min`, `sum`, ... — walking its elements in
index order; `map` and `filter` give an Iterator, not a Tuple.

### Destructuring

A tuple binding `let (a, b) = t` unpacks the tuple into named slots.
Element count must match exactly; mismatches throw `ValueError`. Tuple
patterns also work in `match` arms and nest naturally:

    let (x, y, z) = (10, 'hi', 3.14)
    let (p, (q, r)) = (1, (2, 3))    # nested

    let kind = match (1, 2) {
      (0, 0) => 'origin',
      (a, b) => 'other',
    }

An object pattern takes a `...rest` that binds the entries it did not name, as
a new `Object` (the pattern table has the rules):

    let {name, ...others} = {name: 'Rex', age: 3, kind: 'dog'}
    # name == 'Rex', others == {age: 3, kind: 'dog'}
    let {password, ...safe} = user       # `user` without `password`

**A namespace whole.** `let {*} = NS` takes every member of a namespace the
standard library writes in Culebra (`Synth`, `Kauai`, `Time`, …), as a
pattern naming them all would:

    {
      let {*} = Synth
      let samples = render(sine(hz(69)) * 0.2, 0.01)
    }

Its right side is the namespace's name, after a plain `let`, and it heads
its block (the module, a function's body, a `{ }`): it comes before the
block's other statements, so what the block's names mean is settled where
it opens. A member named like a keyword, or with a leading `_`, is left out
(`NS.name` still reaches it). A name it takes that already means something there — one the block or
an enclosing scope declares (the top level included, unlike a plain `let`'s
shadowing), one an earlier `{*}` took, a builtin — is a `ShadowError` before
the program runs; name the members one by one then (`let {a, b} = NS`). A
native namespace (`Math`, `IO`, …) has no member list ahead of the run, so
`let {*} = Math` is a `SyntaxError` that asks for the names one by one.

**Parallel / swap assignment.** Dropping `let` reassigns *existing*
variables instead of declaring new ones — the RHS is fully evaluated
before any binding, so swaps and rotates need no temporary:

    mut a = 1
    mut b = 2
    (a, b) = (b, a)              # swap → a == 2, b == 1
    (x, y, z) = (y, z, x)        # rotate

Each target behaves exactly as it would on its own: an existing binding
is reassigned (an immutable one raises `ImmutableError`), and a name
that is not visible is declared, just as bare `x = v` does. Array and
object patterns work too: `[p, q, _] = xs`, `{g, h} = rec`.

The pattern is matched against the value before any target is written,
so a shape mismatch (`ValueError`) writes nothing — `[a, 5] = [9, 6]`
leaves `a` alone rather than assigning `9` and then failing on the `5`.
An `ImmutableError` is a different failure: it is raised as that target
is written, so targets to its left already hold their new values.

**Index and property targets.** A target may also be an index or
property chain, so swapping elements needs no temporary either:

    (p[i], p[j]) = (p[j], p[i])              # swap two elements
    (m[0][1], m[1][0]) = (m[1][0], m[0][1])
    (self.front, self.back) = (self.back, self.front)
    (a, o.count) = f()                       # names and chains may mix

A chain target writes through the same rules as the single-target form
(`p[i] = v`, `o.a = v`) — including `__setindex__` on a class instance,
and including the fact that an immutable *binding* holding a mutable
container still permits `xs[0] = v`.

The right-hand side is evaluated once, must be an `Array` or `Tuple`,
and must hold exactly one element per target; anything else raises
`ValueError`. Its elements are read before any target is written, so a
target may safely refer to the right-hand side itself
(`(p[1], p[0]) = p`), and a mismatch writes nothing at all. Targets are
then written left to right, each evaluating its own receiver and index
at that point.

Targets are a flat list: nested patterns and `...rest` belong to the
pattern forms above and do not mix with chains. A call is never a
target (`f() = v` is a `SyntaxError`).

---

## Sets

A `Set` is an insertion-ordered collection of unique hashable values.
`Set(...)` builds one from its arguments, any number of them; `Set.new(...)`
is the same call. Braces are always an Object's — `{a, b}` of bare names is
the Object shorthand — so a Set has no literal of its own, and one shows as
the call that builds it:

    let s     = Set(1, 2, 3)
    let one   = Set(x)                 # one member, a name like any value
    let none  = Set()                  # empty; `{}` is the empty Object
    let mixed = Set(1, 'two', 3.14, true)
    inspect(s)                         # => Set(1, 2, 3)

`{1, 2}` is a `SyntaxError` that says so. From a collection already built,
`to_set()` makes one (`[x, y].to_set()`, `it.to_set()`).

Duplicate elements collapse on construction. Membership uses the same
key identity as Object keys, which distinguishes types rather than
numeric value — so `Set(1, 1.0, true)` keeps all three elements, exactly
as those three are three distinct Object keys. An element that cannot be
hashed raises `TypeError` wherever one is looked up (`contains`,
`remove`), however many members the Set has.

Equality ignores order:

    Set(1, 2, 3) == Set(3, 2, 1)     # true

Built-in methods:

| Method         | Description                                        |
|----------------|----------------------------------------------------|
| `size()`       | Element count (`Long`)                             |
| `empty()`      | `Bool` — is `size()` zero?                         |
| `presence()`   | The set unchanged if non-empty, else `nil`         |
| `contains(x)`  | `Bool` — is `x` a member?                          |
| `union(b)`     | New `Set` of all elements from this and `b`        |
| `intersect(b)` | New `Set` of elements present in both              |
| `diff(b)`      | New `Set` of elements in this but not in `b`       |
| `sym_diff(b)`  | New `Set` of elements in either but not both       |
| `subset(b)`    | `Bool` — every element of self is in `b`           |
| `superset(b)`  | `Bool` — every element of `b` is in self           |
| `to_array()`   | Fresh `Array` with the members in insertion order  |
| `iter()`       | Iterator yielding members in insertion order       |
| `add(x)`       | Insert `x`; returns `true` if newly added |
| `remove(x)`    | Remove `x`; returns `true` if present |

A Set also has every iterator method (§18.5) — `map`, `filter`, `any`,
`all`, `sorted`, `collect`, `min`, `sum`, ... — walking its members in
insertion order; `map` and `filter` give an Iterator, not a Set.

The set-operation methods preserve the left operand's insertion order
for elements that survive. `.add(x)` and `.remove(x)` may shadow a
user-defined Object method of the same name (e.g. a `Calculator.add(1)`
class method), so both backends emit a runtime tag dispatch at the
call site: Set receivers go to the set primitive, Object receivers go
to the user property. Works on the VM and JIT (and AOT).

Set operations are method-only: `union`, `intersect`, `diff`,
`sym_diff`. There are no `|` / `&` / `-` / `^` operator forms —
the `|` close delimiter of lambda parameters made the operator
ambiguous to a stateless PEG parser, so all four operations route
through methods for consistency. Operators otherwise stay reserved for
math types (Long, Float, Tensor, user numeric classes via `__add__`
etc.); the one exception is `+`, which also concatenates strings (§8)
and Arrays (§9). A `Set` has no `+` — `to_array()` first, or `union`.

---

## 11. Functions and closures

### Function literals

    fn () { nil }
    fn (x) { x + 1 }
    fn (mut x) { x = x + 1; x }
    fn (a: Long, b: Long) -> Long { a + b }
    fn (name, greeting = 'hello') { "{greeting}, {name}" }

Functions are first-class values and the only way to define a reusable
piece of code. Bind a literal like any other value
(`name = fn (...) { ... }`), or use the declaration form
`fn name(...) { ... }`. Only the declaration form can take part in
[multimethod dispatch](#20-multimethods), and only it gives `fn.name` a
source-level name. A `fn` literal can be a [generator](#generators-yield);
a `|...|` lambda cannot.

### Lambda sugar `|x| ...`

A lighter form is available for the common case of passing a tiny
function to a higher-order call:

    add   = |x, y| x + y                 # expression body
    sq    = |x| x * x
    noop  = || 42                         # zero params
    scale = |x, y| {                      # block body
      let factor = 10
      x * y * factor
    }
    abs_v = |x| if x < 0 { -x } else { x } # if/while/for/match/try
                                          # are expressions, so they
                                          # work as the body
    xs.map(|x| x * 2)                     # passes cleanly as a functor

The body is normally a single expression. For multiple statements,
intermediate `let`, or side effects, use a braced block:

    clamp = |v, lo, hi| {
      mut x = v
      if x < lo { x = lo }
      if x > hi { x = hi }
      x
    }

Both forms are semantically identical to `fn (...) { ... }`:

* Captures variables from the enclosing scope.
* Accepts the same `mut` / type-annotation / default-value parameter
  forms: `|mut x = 10| x + 1` works just like `fn (mut x = 10) x + 1`.
* Self-reference via `fn` works the same as in a named function.
* No return-type annotation slot (keep lambdas short; use `fn` for
  functions whose signature deserves the annotation).

The `|` delimiter is not ambiguous with pattern alternation (which
only appears inside `match` arms) or logical `||` (which never starts
an expression).

### Parameters

* `mut` on a parameter makes that parameter binding mutable inside
  the body. Without `mut`, reassigning the parameter raises
  `ImmutableError: cannot reassign 'x' (declared without 'mut')`.
* Optional type annotations are enforced on entry (§14).
* A parameter may have a default value via `name = expr`. When the
  caller omits the argument, the default is evaluated on each call in
  the function's definition environment, extended with the bindings the
  frame makes before its parameters — the receiver `self`, the recursion
  handle `fn`, and any earlier parameter — so both `fn (a, b = a + 1)`
  and `m(k = self.n)` work. A later parameter is not in that
  environment, for a closure in the default either: with a top-level
  `b`, `fn (x = b, b = 5)` and `fn (x = || b, b = 5)` read that `b`.
  What a default declares is its own and ends with it; the body does
  not see it. In a constructor the instance already exists
  but its field initializers have not run yet, so `self`'s fields read
  `nil` there. Default parameters must follow all required parameters.
* A parameter may be a **destructuring pattern** — `fn ({x, y})`,
  `fn ([a, b])`, `fn ((k, v))`, and the lambda form `|{a, b}|`. The
  argument is matched against the pattern at entry and its names are
  bound in the body; a shape mismatch raises `ValueError`. Patterns
  nest (`fn ({user: {name}})`) and mix with normal params
  (`fn (factor, {x, y})`).

      fn dist({x, y}) { x * x + y * y }
      dist({x: 3, y: 4})          # → 25
* A final parameter written `*name` is a **positional catch-all**: it
  collects every positional argument beyond the regular params into an
  `Array` (empty when there are none). It must be the last parameter.

      fn f(first, *rest) { [first, rest] }
      f(1, 2, 3)                  # → [1, [2, 3]]
      f(1)                        # → [1, []]

  A `*args` declaration also opts the function into **variadic
  dispatch**: it matches any call with at least the regular-param count,
  but a fixed-arity overload always wins a tie, and among variadic
  candidates the one with more regular params is the more specific.

      fn h(x: Long) { "exact" }
      fn h(*xs)     { "variadic" }
      h(1)                        # → 'exact'  (fixed-arity wins)
      h(1, 2)                     # → 'variadic'

### Spreading positional arguments: `*`

`*xs` in a call passes the elements of `xs` as positional arguments,
in order, where it stands among the others. It takes what a `...xs`
element of an Array literal takes (`Array`, `Tuple`, `Set`; anything
else is a `TypeError`), may appear more than once, and mixes with
keyword arguments and `**` splats like any positional argument:

```culebra
let f = fn (x, y = 10, z = 100) { [x, y, z] }
let xs = [1, 2]
inspect(f(*xs))                 # => [1, 2, 100]
inspect(f(0, *[5]))             # => [0, 5, 100]
inspect(f(*xs, z: 3))           # => [1, 2, 3]
inspect(Math.max(*xs, *(7, 4))) # => 7
```

The methods of the built-in value types bind by a count fixed where
they are written, so they refuse a `*` spread with a `TypeError` (see
"Built-in methods bind positionally").

### Keyword arguments and `**` splat

A call site may pass arguments by name (`name: value`) and/or expand
an Object as kwargs (`**obj`). Forms:

    let f = fn (x, y = 10, z = 100) { x + y + z }

    f(1, 2, 3)                  # positional
    f(1, z: 5)                  # kwargs (y defaults)
    f(z: 3, y: 2, x: 1)         # any order

    let opts = {y: 7, z: 8}
    f(1, **opts)                # splat an Object as kwargs
    f(1, **opts, z: 100)        # explicit kwarg overrides splat
    f(1, **{y: 2}, **{y: 5})    # multiple splats: later wins

Catch-all `**rest` collects every kwarg that isn't claimed by a
declared parameter into an Object, bound to the rest parameter's
name. It must be the last parameter.

    let route = fn (path, **opts) {
      route_internal(path, opts.method, opts.headers, opts.body)
    }

    route('/users', method: 'GET')             # opts = {method: 'GET'}
    route('/users', method: 'POST', body: '…') # opts = {method, body}

A keyword whose value is the variable of the same name may drop the
value: `f(x:)` is `f(x: x)`, the way the object `{x}` is `{x: x}`. It
mixes with the long form, and only a `:` that closes the argument (a `,` or
`)` follows) is the shorthand.

```culebra
let f = fn (x, y = 10, z = 100) { x + y + z }
let x = 1
let z = 5
inspect(f(x:, z:))      # => 16
inspect(f(x:, z: 7))    # => 18
```

Keyword-only parameters: a bare `*` in the parameter list marks the
boundary; parameters after it can only be passed by name.

    let g = fn (x, *, y, z = 10) { x + y + z }

    g(1, y: 2)            # 13
    g(1, y: 2, z: 3)      # 6
    g(1, 2)               # TypeError: takes 1 positional argument but 2
                          # given ('y' is keyword-only: write y: ...)
    g(1)                  # ArityError: missing required argument 'y'

Rules:

* Positional arguments (a `*` spread among them) must come before
  any kwarg or `**` splat. Mixing
  the other way (`f(x: 1, 2)`) is a `SyntaxError`.
* The same name may not appear twice as an explicit kwarg.
* A name cannot appear both positionally and as a kwarg.
* Unknown kwarg names are a `TypeError` unless the callee declares a
  `**rest` catch-all, which absorbs them.
* A `**` splat operand must be an `Object` with `String` keys only.
* Defaults are re-evaluated on every call, so a mutable default
  (`fn f(xs = [])`) is a fresh value each time rather than one
  accumulating across calls.

A keyword may skip a defaulted parameter: `f(1, z: 3)` against
`(x, y = 10, z = 20)` fills `y` from its default.

**Standard library functions.** A namespace function or bare global
function of the standard library (`Math.clamp`, `JSON.stringify`,
`Canvas.rect`, `to_string`) binds keyword arguments and `**` splats by
the same rules, under the parameter names its reference entry prints —
a required parameter included:

    Math.clamp(x: 5, lo: 0, hi: 3)                      # → 3
    Canvas.rect(**{x: 1, y: 1, w: 6, h: 6, color: c})
    Math.clamp(x: 5, lo: 0)   # ArityError: missing required argument 'hi'

A function that collects `*args` (`Math.max`) has no names to bind and
rejects a keyword with a `TypeError`. The methods of the built-in value
types bind by position instead (see "Built-in methods bind
positionally").

`positional argument follows keyword argument` is raised when the call
runs, not at load, so `try/catch` catches it like any runtime error. The
checks that run at load and that `try` cannot catch are listed under
"Compile-time errors" in §15.

### Return

* The body is a block. The last expression of the block is the
  function's return value.
* `return expr` returns early; `return` (no expression) returns `nil`.
* If a return type is declared (`-> T`), the returned value is checked
  against `T` before control leaves the function, both for natural
  fallthrough and explicit `return`.

### Recursion: `fn`

Within a function body, `fn` refers to the function value currently
being executed. Recursion without giving the function a name:

    fib = fn (x) { if x < 2 { x } else { fn(x - 1) + fn(x - 2) } }

In a `fn name` declaration, `fn` is the body that is running: one
overload of `name`, while the name itself is the dispatcher over all of
them, a different value. So `fn(...)` calls that same body again; call
the function by its name to choose among its overloads anew.

```culebra
let g = fn (k) { fn }
fn h(k) { fn }
inspect(g(0) == g)   # => true
inspect(h(0) == h)   # => false
```

Reading `fn` outside any function body raises `NameError: undefined
variable 'fn'` where it is read. `fn` cannot be declared under any
spelling (`fn (fn) {}`, `for fn in xs {}`): that is a `SyntaxError`
(`'fn' is a reserved name and cannot be declared`).

### Methods: `self`

`self` is bound for the duration of a method call. Outside a method
call, `self` is not in scope; accessing it raises
`undefined variable 'self'`.

### Closures

Function literals capture their lexical environment by reference.

* Variables read inside a nested function look up the scope chain
  until found.
* `x = v` inside a nested function reassigns an outer binding if `x`
  exists in an outer scope; otherwise creates a new local.
* Captured mutable variables (e.g., via `mut x` in an outer scope) are
  shared: changes are visible to every closure that captured them and
  to the outer scope itself — capture is by reference, not by value.

Example:

    make_counter = fn () {
      mut n = 0
      fn () { n = n + 1; n }
    }
    c1 = make_counter()
    c2 = make_counter()
    inspect(c1())   # 1
    inspect(c1())   # 2
    inspect(c2())   # 1, independent

In the JIT, captured mutable variables are allocated in heap **cells**
so that multiple closures can share the same slot. See §17.

### Generators (`yield`)

A function whose body contains `yield` is a **generator function**: a
`fn` declaration, a `fn` expression, a class method, a trait's default
method. Calling it does not run the body: it returns an Iterator
(§18.5), and the body advances one `yield` at a time as the consumer
pulls values out of it.

```culebra
fn counter() {
  yield 1
  yield 2
  yield 3
}
inspect(counter().collect())  # => [1, 2, 3]
```

`yield expr` is a **statement**, not an expression. It hands a value to
the consumer and evaluates to nothing itself, so `let x = yield 1` is a
syntax error. Values travel out of a generator only — there is no
`send()` and no way to resume a suspended body with a value.

`yield from expr` delegates to any iterable — an `Array`, a `String`,
a lazy chain, or another generator — yielding each of its elements
before the delegating body resumes:

```culebra
fn inner() {
  yield 'x'
}
fn mixed() {
  yield from [1, 2]
  yield from inner()
  yield 'done'
}
inspect(mixed().collect())  # => [1, 2, 'x', 'done']
```

Recursive traversals compose from it, which is the usual reason to
reach for delegation:

```culebra
fn walk(node) {
  yield node.value
  for kid in node.kids {
    yield from walk(kid)
  }
}
let leaf = {value: 3, kids: []}
inspect(walk({value: 1, kids: [{value: 2, kids: [leaf]}]}).collect())  # => [1, 2, 3]
```

**The generator object.** What the call returns is an Iterator: it
carries `iter` / `has_next` / `next` / `dispose`, so it drives `for`-in,
the lazy combinator set (§18.5), and any other consumer of the
protocol. Suspension makes unbounded sources practical:

```culebra
fn nat() {
  mut i = 0
  while true {
    yield i
    i += 1
  }
}
inspect(nat().map(|x| x * x).take(5).collect())  # => [0, 1, 4, 9, 16]
```

The call binds the parameters, as any call does: a default is
evaluated and a declared type is checked there. The body starts on the
first `has_next()`, which runs it to its next `yield` and holds that
value for `next()`. A generator is **one-shot**: once drained it stays
exhausted, and iterating the same object again produces nothing. Call
the function again for a fresh run.

Whichever function made it, a generator's `type_of` is `'Generator'`
and it prints as `Generator {}`: what the suspended body holds is not
among its properties. Two generators are equal only when they are the
same object. A generator belongs to the isolate that made it and is
not Sendable (stdlib `Isolate`).

```culebra
fn count(n) {
  for i in 0..n {
    yield i
  }
}
let g = count(3)
inspect(type_of(g))     # => 'Generator'
inspect(g == g)         # => true
inspect(g == count(3))  # => false
```

**Inside the body**, `yield` may appear at any depth in `while`, `for`,
`if` and `{ }` bodies, and `break` / `continue` / `return` behave as they
do in a normal function — `return` ends the generation. A `defer` runs
when its scope is left, as in a normal function (§15): a loop body's
defer on every iteration, the body's own when the body finishes. A
`for`-in in the body closes its iterator the same way, and a local
with a `__drop__` (§17) is dropped when its scope is left.

```culebra
fn rows() {
  for id in [1, 2] {
    defer {
      inspect("close {id}")
    }
    yield id
  }
}
for r in rows() {
  inspect(r)
}
# => |
# 1
# 'close 1'
# 2
# 'close 2'
```

A class method that yields is how an object makes itself iterable: a
`for` over the object walks what its `iter()` returns, and a method
generator reads `self` as any method does. A `static` method, a getter
and a fn written as an object property work the same way, the last with
the object it is called on as `self`.

```culebra
class Bag {
  new(@items) {}
  iter() {
    for x in self.items {
      yield x
    }
  }
}
for x in Bag.new([1, 2]) {
  inspect(x)
}
# => |
# 1
# 2
```

A `yield` may sit in the body of a `try` or of its `catch`. A throw
from the code that runs after a resume is caught by the `try` the
`yield` is in, exactly as in a function that did not suspend; closing
the generator while it is suspended there leaves through the region
without running the `catch`, running the defers that are pending:

```culebra
fn guarded(n) {
  try {
    yield 'start'
    if n > 0 {
      throw "bad {n}"
    }
    yield 'ok'
  } catch e {
    yield "caught {e}"
  }
  yield 'end'
}
inspect(guarded(0).collect())  # => ['start', 'ok', 'end']
inspect(guarded(2).collect())  # => ['start', 'caught bad 2', 'end']
```

A `fn name` declared in the body binds as it does in any function: in
the scope it is written in, visible to the closures that read it, and
free to read the body's variables, whatever the `yield`s around it have
done.

`self` in the body is what it is in a function declared there: inside
a method, that method's receiver (kept across the `yield`s, and after the
method has returned), and a `NameError` where no receiver is around. A
function written as an object property inside the body has its own
`self`, the object it is called on (§10).

```culebra
class Shelf {
  new() {
    self.books = ['a', 'b']
  }
  titles() {
    fn each() {
      for b in self.books {
        yield b
      }
    }
    return each()
  }
}
inspect(Shelf.new().titles().collect())  # => ['a', 'b']
```

A generator can also stop while suspended: the consumer leaves its
`for`-in by `break`, `return` or an exception, a terminal method
finishes early (§18.5), `dispose()` is called, or the last reference to
the generator goes away. The defers still pending run then, innermost
first, and the locals still in scope are released — cleanup does not
depend on the body reaching its end. A value `has_next()` was holding
for `next()` is released with them.

```culebra
fn two() {
  defer {
    inspect('closed')
  }
  yield 1
  yield 2
}
for v in two() {
  inspect(v)
  break
}
# => |
# 1
# 'closed'
```

An exception that leaves the body ends the generator too. The body's
pending defers run as it unwinds, the exception reaches whoever asked
for the next value, and the generator is exhausted from then on:

```culebra
fn broken() {
  defer {
    inspect('closed')
  }
  yield 1
  throw 'boom'
}
let b = broken()
inspect(b.next())
inspect(try { b.next() } catch e { "caught {e}" })
inspect(b.has_next())
# => |
# 1
# 'closed'
# 'caught boom'
# false
```

**Restrictions.**

* `yield` may not appear inside a `defer` block: a defer runs as its
  scope is left, including when the generator is closed there, and a body
  that suspended again could not be closed. The parser rejects it with
  `SyntaxError: yield cannot appear inside a defer block`. Yield before
  the scope ends.
* `yield` has to be in the body of a function or a method. At the top
  level of a file, in a `|...|` lambda (its body is an expression), in a
  constructor `new` and in `__drop__`, it is rejected at parse time:

      SyntaxError: yield can only appear inside the body of a function
      or a method (not `new` or `__drop__`): the top level of a file, a
      `|...|` lambda, a constructor and `__drop__` cannot be generators.
      Move the yield into a named fn and call it instead.

  The check runs when the file is loaded, so every backend rejects the
  same programs at the same position.
* A generator cannot be resumed while its body is running: `has_next()`
  or `next()` called on it from inside its own body raises `ValueError:
  generator already running`. An iterator the standard library makes
  (a lazy chain, a range's, a string's) has the same rule (§18.5).
* A name in the body means what it means in any function. Each
  declaration makes a variable of its own, which lives as long as its
  scope: a `let` in a block, an arm or a loop body is not the outer
  variable of that name, and each pass of a loop has its own. A store to
  a variable declared without `mut` raises `ImmutableError`, and the
  load-time checks on names (§6) hold for the body as for any other. An
  `effect fn` body and a `handle` body follow the same rule (§16).
* A bare `perform` in the body is answered by the handlers installed
  around the call that resumes it, and a self-contained `handle { ... }`
  expression or an `effect fn` declared inside the body works (§16).

An identical program yields identical values under the VM, the JIT,
and an AOT binary.

---

## 12. Control flow

### `if`

    if cond { then_block }
    if cond { then_block } else { else_block }
    if c1 { b1 } else if c2 { b2 } else { b3 }
    if init; cond { … }

`cond` must be truthy-convertible (`Bool` or `Long`). `if` is an
expression; its value is the taken branch's last expression, or `nil`
if no branch is taken (no `else` and the `if` was false).

Like `while`, `if` accepts an optional **init clause** — declarations
before the condition, split by `;` — scoped to the whole `if` / `else
if` / `else` chain (the same form as [`while`](#while)):

```culebra
# doctest: skip
if mut d = compute(n); d > threshold {
  use(d)  # d is in scope here …
} else {
  fallback(d)  # … and here, but not after the chain
}
```

Each binding must be a declaration (`let` / `mut`); a bare `if x = 0;
…` is a `SyntaxError`. Multiple bindings use `,`
(`if mut a = f(), mut b = g(); …`).

Each arm (the `then` body, every `else if`, the `else`) is a scope of its
own, like a `{}` block (§6 Scope). A name declared in an arm is not visible
after the `if`; bind the value of the `if` to get it out:

```culebra
fn pick(c) {
  x = if c { 1 } else { 2 }
  x
}
inspect(pick(true))   # => 1
inspect(pick(false))  # => 2
```

Reading an arm's name after the `if` (`if c { x = 1 } else { x = 2 }`, then
`x`) is a load-time `NameError`.

### Statement modifiers (`if` / `unless`)

    stmt if cond
    stmt unless cond

A trailing `if` / `unless` (Ruby's statement modifiers) runs `stmt`
only when `cond` is (`if`) or is not (`unless`) truthy — `unless` is
exactly `if !cond`. It desugars to an ordinary `if cond { stmt }` /
`if !cond { stmt }` before either backend sees it, so it is `nil`
when the condition doesn't hold, same as a bodyless `if`:

```culebra
mut i = 0
while i < 10 {
  i = i + 1
  break if i > 5
  continue unless i % 2 == 0
  println(i)
}
# => 2
# => 4
```

The modifier attaches to a whole **statement**, not an arbitrary
expression — `f(1 if true)` is a `SyntaxError`, exactly as in Ruby.
Its value only shows through when the modified statement is the last
one in a block or function body:

```culebra
fn grade(v) {
  return "small" if v < 10
  return "big" unless v < 100
  "medium"
}
inspect(grade(5))    # => 'small'
inspect(grade(500))  # => 'big'
```

A declaration (`let`, `mut`, a declaring destructure, `fn`, `class`,
`enum`, `effect fn`) and a `defer` take no modifier. The
statement is the arm of the `if` it desugars to, and an arm is a scope of
its own (§6 Scope): the declaration would end with the arm and the
`defer` would run at once, so both are a `SyntaxError`. A bare
`x = v if c` writes the `x` already in scope and is allowed:

    let x = 1 if c                   # !! SyntaxError
    defer { close() } if c           # !! SyntaxError
    x = 1 if c                       # OK: writes the `x` in scope
    let y = if c { 1 } else { 0 }    # declare the value of an `if`
    defer { if c { close() } }       # put the test inside

`unless` is a reserved word only at the assignment-target position,
like the rest of the [hard-reserved keywords](#keywords) — it stays a
valid parameter name, object key, and property name.

### `cond`

    cond { test => body, ..., _ => default }

The subjectless multi-way conditional (Elixir's `cond`, Kotlin's
argless `when`): arms are tried top to bottom, and the value of the
first arm whose `test` is truthy becomes the value of the whole
expression. `_` is the always-match wildcard, conventionally last —
arms after a matched `_` never run. If no arm matches, the value is
`nil` (like an unmatched `match`).

```culebra
fn grade(n) {
  cond {
    n >= 90 => 'A',
    n >= 80 => 'B',
    _ => 'C',
  }
}
inspect(grade(85))  # => 'B'
```

A `test` follows the same truthiness rule as `if` (`Bool` or `Long`,
zero falsy), and may be any expression — calls, `&&`/`||`,
comparisons. An arm body follows the same
[expression-or-block](#arm-bodies) rule as `match` arms: a bare
expression, or a brace block that yields its last statement's value
and forms its own scope. Every arm is a scope of its own, block or bare
expression, and so is each arm of the ternary `c ? a : b` (§6 Scope).

Use `cond` in place of a `match true { _ if … => ... }` guard chain
when there is nothing to match on — it reads as a priority-ordered
list of conditions rather than a match against a dummy subject.

### `while`

    while cond { body }
    while init; cond { body }

`while` is a statement; its value is `nil`. `break` and `continue`
work inside the loop body. The body is a fresh scope per iteration
(like `for` — see [Scope](#scope)).

An optional **init clause** — a comma-separated list of declarations
before the condition, split by `;` — binds variables scoped to the
loop, so a counter no longer leaks into the enclosing scope:

    while mut i = 0; i < len {
      out.push(i)
      i = i + 1
    }
    # `i` is not visible here

The init variables persist across iterations (a body `i = i + 2`
re-assigns) and are dropped when the loop exits by any path (normal,
`break`, or an exception). Multiple bindings use `,`:

    while mut i = 0, mut j = xs.size() - 1; i < j { i = i + 1; j = j - 1 }

Each binding must be a declaration (`let` or `mut`); a bare
`while x = 0; …` is a `SyntaxError` (it would reassign an outer `x`
rather than scope one to the loop). Destructuring binds too:
`while mut (a, b) = pair; …`.

### `for` ... `in`

    for var in iterable { body }

Iterates by calling `iterable.iter()` once, then driving the returned
iterator with `has_next()` / `next()`: while `has_next()` is `true`,
`next()` produces the element bound to `var` in a fresh scope per
iteration (see §18.5).

```culebra
for x in [1, 2, 3] {
  inspect(x)
}

for k in {b: 2, a: 1} {
  inspect(k)
}  # keys, ascending

for i in 0..10 {
  inspect(i)
}  # exclusive (0..9)
for i in 0..=10 {
  inspect(i)
}  # inclusive (0..10)
```

Range values `a..b` (exclusive) and `a..=b` (inclusive) iterate the
same lazy integer sequence as `range`. A bounded range (both `Long`
endpoints present) is iterable; an open-ended range used for slicing
(`xs[2..]`) has no iteration end and raises if iterated.

An endpoint may also be a `Float`. Such a range is a numeric interval
rather than a sequence: it can be built, displayed and compared, but
iterating it, slicing with it or passing it to `grid` raises
`TypeError` (`expected Long, got Float`) where that happens. An
endpoint that is not a number raises `TypeError` where the range is
built.

```culebra
inspect(0.0..0.86)          # => 0.0..0.86
inspect(..0.5)              # => ..0.5
inspect(1..3 == 1.0..3.0)   # => true
```

A range takes an optional `by <step>` clause to iterate by something
other than 1, including descending (`step` negative). The step is
always a `Long`:

```culebra
for i in 0..10 by 2 {
  inspect(i)
}  # 0, 2, 4, 6, 8
for i in 10..0 by -2 {
  inspect(i)
}  # 10, 8, 6, 4, 2
```

`step` must not be `0` (raises `ValueError` when the range is
iterated). Slicing (`xs[a..b by n]`) ignores `step` — it only affects
iteration.

**Building one from computed parts** — `Range(start, end, inclusive = false,
step = 1)`. The literal states in syntax what it cannot state at runtime:
which end is open, and whether the range is inclusive. The constructor takes
both as values, and `nil` for an endpoint is the open form (`a..`, `..b`,
`..`). A zero step raises `ValueError`, as the literal's does.

```culebra
inspect(Range(1, 5))              # => 1..5
inspect(Range(1, 5, true))        # => 1..=5
inspect(Range(1, 9, false, 2))    # => 1..9 by 2
inspect(Range(2, nil))            # => 2..
inspect(Range(1, 5) == 1..5)      # => true
```

A range is what `a..b` or `Range(...)` built, not whatever wears its fields:
an Object carrying the same keys is an ordinary Object, and slicing,
iterating or passing it to `grid` raises rather than treating it as a range.

**Membership** — `r.contains(x)` tests the interval: `start <= x` and
`x < end` (`x <= end` for `..=`), where an open end bounds nothing. A
`Long` and a `Float` compare the way `<` compares them. An argument that
is not a number, and `NaN`, lie outside every range, so the call never
raises for its argument. A range with a `by` step other than 1 raises
`ValueError`.

```culebra
inspect((0..10).contains(5.5))       # => true
inspect((0.0..0.86).contains(0.86))  # => false
inspect((..=0.5).contains(0.5))      # => true
inspect((0..10).contains('a'))       # => false
```

**Iterator methods** — a range that iterates has every method of §18.5
(`(1..n).map(f)`, `(0..n by 2).filter(p).count()`, `(1..=3).sum()`),
each call walking it from the start; `map` and the other non-terminals
give an Iterator, so `.collect()` makes an `Array` of one.

**Backwards** — `r.reversed()` walks the same values last first, as an
Iterator: `(1..=3).reversed()` gives 3, 2, 1, and `(0..10 by 3)` gives
9, 6, 3, 0.

```culebra
inspect((0..10 by 3).reversed().collect())  # => [9, 6, 3, 0]
```

**Binary search** — `r.partition_point(p)`, for a `p` that holds over the
first values of the walk and fails over the rest, gives the first value
where it fails, found by halving: about log2(n) calls of `p`. When `p`
holds for all, it gives the value the walk would reach after its last
(`end` for `a..b`), and raises `ValueError` if no `Long` is there. The
Array method of the same name (§18.2) gives an index instead; over
`0..xs.size()` the two agree.

```culebra
inspect((0..=1000).partition_point(|x| x * x <= 99))  # => 10
inspect((5..10).partition_point(|x| x < 7))           # => 7
inspect((0..10).partition_point(|x| true))            # => 10
```

**Destructuring loop variable.** The `var` may be a pattern, matched
against each element's shape (a mismatch raises `ValueError`).
Comma-separated targets without parens are sugar for a tuple pattern:
`for k, v in xs` means `for (k, v) in xs`. The bracket form `[a, b]` and
the tuple/bare form `(a, b)` / `a, b` are interchangeable — either matches
any indexed sequence (`Array` or `Tuple`) of the right length, so the
pattern's punctuation is style, not a type constraint. This holds for
assignment destructuring too: `[a, b] = (1, 2)` and `(a, b) = [1, 2]`
both bind.

```culebra
# doctest: skip
for [a, b] in [[1, 2], [3, 4]] { inspect(a + b) }      # array pattern
for (k, v) in [(1, 'a'), (2, 'b')] { inspect(k) }      # tuple pattern
for k, v in {a: 1, b: 2} { inspect("{k}={v}") }        # bare comma == (k, v)
for i, v in xs.enumerate() { ... }                  # (index, value) tuples
```

The iterator protocol (see §18.5) requires the target to be either an
`Object` (or subtype `Array`) with an `iter` method, or an object
already playing the iterator role with `has_next` / `next` methods.
Passing any other type raises `TypeError`.

Iterating a `Set` walks a snapshot of the members taken when the iterator
is created: mutations made by the loop body change the set but not the
walk. An `Object` snapshots only its keys — removed keys are skipped and
values are read live (see §18.5). An `Array` is read live, one index per
step.

`for` is a statement; its value is `nil`. Shadow rules apply to
`var`: if it would shadow a closure-captured name from an enclosing
function, the script is rejected (see §6).

**JIT**: `for` / `break` / `continue` compile under `--jit` for
direct iteration over `Array`, `Object` (yields `(key, value)` pairs in
insertion order), and `String` (UTF-8 scalar walk). Objects that carry their
own `iter` property (user-defined iterators, `range`,
`String.code_points()` / `.graphemes()`, iterator method chains) are
driven through the iterator protocol at runtime, with a native-loop
fast path preserved for the Array/String/keys cases.

### `break` and `continue`

    break           # exit the innermost enclosing loop
    continue        # skip to the next iteration of the innermost loop

Valid only inside `for` or `while`. Using them outside a loop is a
`SyntaxError`, checked before the program runs. `break` / `continue` do
not carry a value (the loop's value remains `nil`).

Both are **expressions** (§3), so they need no statement position of
their own — a `match` arm (`')' => break`), a `cond` arm, or either side
of a ternary takes one directly. See [Arm bodies](#arm-bodies) for the
arm form, and [Diverging expressions](#diverging-expressions) for what
this means in the middle of a larger expression.

**Labels.** A `while` or `for` may carry a label, and `break` / `continue`
may name one — the jump then leaves (or advances) *that* loop rather than
the innermost:

    label: while cond { body }
    label: for var in iterable { body }

    break label       # exit the loop named `label`
    continue label    # next iteration of the loop named `label`

```culebra
let grid = [[1, 2], [3, 4], [5, 6]]
mut found = nil
search: for row in grid {
  for cell in row {
    if cell == 4 {
      found = cell
      break search
    }
  }
}
inspect(found)  # => 4
```

The label must sit on the same line as its `break` / `continue`, so a bare
`break` followed by a line that starts with an identifier stays two
statements. A label reaches only the loops of the function it is written
in — a `break outer` inside a nested `fn` or a `defer` block is the same
`SyntaxError` a bare `break` there is. Naming a label no enclosing loop
carries, or reusing a label an enclosing loop already carries, is a
`SyntaxError` checked before the program runs.

A label is not a binding: the name stays available for a variable, and
the same label may name a loop in a sibling nest.

Leaving a nest by label is the same exit as leaving one loop at a time —
the abandoned loops run their `defer` blocks (innermost first) and close
their iterators before the jump lands.

### `nobreak` (loop-else)

    while cond { body } nobreak { … }
    for var in iterable { body } nobreak { … }

An optional `nobreak { … }` block after a `while` or `for` runs **only
when the loop finishes normally** — the condition became false, or the
iterator was exhausted — and is **skipped when the loop exits via
`break`** (and also by `return` or a throw, which unwind past it). These
`nobreak` names the condition it tests — it runs when no `break`
happened — so the block needs no comment to say when it fires. It
carries no value (the loop stays `nil`).

The canonical use is search — the block is the "not found" branch, with
no flag variable:

```culebra
fn find(xs, target) {
  for x in xs {
    if x == target {
      return "found"
    }
  } nobreak {
    return "not found"  # only reached if the loop never broke
  }
}
```

A `while` init clause is in scope in its `nobreak` block (the counter
survives to the post-loop step); a `for` loop variable is not (it is
per-iteration and already gone). A `break` / `continue` inside a
`nobreak` block belongs to an *enclosing* loop, since the block runs
after this loop has finished — including by label, so a labelled
`break` there leaves the nest the way it does anywhere else. A loop
abandoned by a labelled `break` from inside its body does **not** run
its own `nobreak` block: it was broken out of. `nobreak` is a contextual
keyword —
recognized only in this trailing position, so it stays usable as an
ordinary identifier elsewhere.

### `return`

Valid only inside a function body. Exits the enclosing function with
the given value (or `nil`). `return` outside any function is a
`SyntaxError` (checked before the program runs) — a script ends at its
last statement, or exits early via `Sys.exit`.

Like `break` and `continue`, `return` is an expression, so
`_ => return x` is a legal `match` arm.

### Diverging expressions

`return`, `throw`, `break` and `continue` share a property: none of them
produces a value. Reaching one transfers control elsewhere, so the
expression it sits inside never finishes evaluating. That is why all
four are expressions rather than statements — there is no value for the
surrounding expression to be given, and so no position where one would
be ill-typed:

```culebra
# doctest: skip
let width = "v" + match n {
  # the `+` never completes when n is 4
  4 => break,
  _ => "x",
}
```

Consequences worth knowing:

* Operands evaluated before the diverging one are discarded. In
  `f(a(), match n { 0 => break, _ => b() })`, `a()` has already run when
  the `break` is taken; the call to `f` never happens.
* `defer` blocks still fire on the way out, innermost first, exactly as
  they would for the statement spelling (§15).
* `break` / `continue` bind to the nearest enclosing *loop*, never to
  the `match` or `cond` they appear in — those are expressions, not
  control-flow scopes, so there is no "exit the match" reading to
  confuse them with.
* The check that a `break` has an enclosing loop, and a `return` an
  enclosing function, runs before the program does and is a
  `SyntaxError` in expression position just as in statement position.

Being an expression does not make one bind tighter. `return`'s operand
is a whole expression in either position, so `return 1 + 2` returns `3`
— in a `match` arm exactly as at the head of a statement.

### `debugger`

When the program is run under `--debug`, encountering `debugger`
pauses execution and drops into a simple REPL debugger showing the
current source line. Without `--debug`, `debugger` is a no-op.

---

## 13. Pattern matching

    match subject {
      pattern1 (if guard1)? => body1,
      pattern2 (if guard2)? => body2,
      ...
    }

`match` is an expression. Arms are tried top-to-bottom; the first arm
whose pattern succeeds (and whose guard evaluates truthy) runs its
body and the result is the value of the `match`. If no arm matches,
the value is `nil`.

Like `while` and `if`, `match` accepts an optional **init clause** —
declarations before the subject, split by `;` — scoped to the subject
and every arm (the same form as [`while`](#while)):

    match mut x = compute(n); x {
      0 => "zero",
      v if v > x - 1 => v,    # init var `x` is in scope in guards …
      _ => x                   # … and arm bodies, but not after the match
    }

Each binding must be a declaration (`let` / `mut`); a bare
`match x = 0; …` is a `SyntaxError`. Multiple bindings use `,`
(`match mut a = f(), mut b = g(); a + b { … }`). The init variables are
dropped when the match is left by any path (a matched arm, the no-match
fall-through, or an exception).

### Patterns

| Form              | Matches                                  |
|-------------------|------------------------------------------|
| `0`, `'x'`, `"x"`, `nil`, `true` | Literal equality (a string pattern is `'...'`, a backtick string, or a `"..."` with no interpolation) |
| `-1`, `-2.5`      | A negative numeric literal: equality, of the same type, like `1` |
| `lo..hi`, `lo..=hi`, `..hi`, `lo..` | A `Long` or `Float` inside the interval, as `Range#contains` decides; the bounds are numeric literals |
| `name`            | Any value, binds it to `name`            |
| `_`               | Any value, no binding                    |
| `name: Type`      | Value whose type is `Type`; binds        |
| `Type`            | Value whose type is `Type`; no binding   |
| `p1 \| p2 \| p3`  | Any of the sub-patterns matches; alternatives cannot bind |
| `[p1, p2, ...]`   | `Array` of exactly the same length       |
| `[p1, ...rest]`   | `Array` of ≥ `n−1` elements; `rest` is a fresh `Array` of the remainder |
| `[a, ...m, z]`    | Rest can be in the middle; pre/post positions match fixed elements |
| `{k1, k2}`        | `Object` containing at least those keys; binds each `ki` to `obj.ki` (shorthand) |
| `{k1: p1, k2: p2}` | `Object` whose `k1` matches `p1` and `k2` matches `p2`. Nests freely (`{user: {name}}`). Mixes with shorthand. |
| `{k1, ...rest}`   | `Object` containing `k1`; `rest` is a new `Object` of the other entries, in order. `...rest` comes last, and `{...rest}` alone copies every entry |
| `{}`              | Any `Object` (keys ignored)              |
| `(p1, p2, ...)`   | `Tuple` of exactly the same arity; element-wise sub-patterns |
| `Ok(p1, ...)`     | Enum constructor: matches the variant `Ok` and destructures its positional payload against the sub-patterns. The qualified form `Result.Ok(p)` also requires the value's enum to be `Result` — how two enums that each declare an `Ok` are told apart. See "Sum types". |

### Semantics

* A literal pattern must be a compile-time constant. An *interpolating*
  `"...{x}..."` is a SyntaxError — match against the runtime value with a
  guard instead (`s if s == x => ...`).
* A range pattern matches the numbers `(lo..hi).contains(x)` accepts. A
  `Long` and a `Float` compare the way `<` compares them, so unlike a
  literal pattern it does not care which of the two the subject is:
  `match 5.5 { 0..10 => … }` matches, `match 1.0 { 1 => … }` does not. A
  subject that is not a number, or is `NaN`, falls through without
  raising. The bounds are numeric literals, optionally negated, and take
  no `by`. Leave a space in `5.. =>`: `5..=>` reads as `..=`.

```culebra
kind = fn (x) {
  match x {
    -1 => 'minus one',
    ..0 => 'negative',
    0..=9 => 'digit',
    _ => 'other',
  }
}
inspect(kind(-1))    # => 'minus one'
inspect(kind(-0.5))  # => 'negative'
inspect(kind(3.0))   # => 'digit'
inspect(kind(9.5))   # => 'other'
inspect(kind('a'))   # => 'other'
```

* Patterns are tried left-to-right, and sub-patterns are evaluated
  depth-first.
* A binding `name` introduced by the pattern is visible in the guard
  and the body.
* A bare name is read by its first letter, the way a type name is written
  everywhere else (§14): one that starts with an uppercase letter names a
  type, any other name binds. `Dog => …` is `d: Dog => …` without the
  binding, and takes a type name in any form an annotation writes one —
  `Long?`, `Array<Long>`, `Shape.Point` — with `|` between alternatives
  (`Long | Float => …`). A function type keeps the binding form
  (`f: fn(Long) -> Long => …`). A name no type carries matches nothing: it is
  never read as a value, so a constant is compared in a guard
  (`n if n == LIMIT => …`). A binding whose name starts with an uppercase
  letter is written with its type, `N: Any`.

```culebra
class Dog {
  new(@name) {}
}
kind = fn (v) {
  match v {
    Dog => 'a dog',
    Long | Float => 'a number',
    other => "something else: {other}",
  }
}
inspect(kind(Dog('Rex')))  # => 'a dog'
inspect(kind(2.5))         # => 'a number'
inspect(kind('s'))         # => 'something else: s'
```

* That reading belongs to a pattern that tests — a `match` arm, a `catch`
  clause (§15). Where a pattern declares or assigns, every name is a
  target whatever its case: `let [N, M] = pair`, `(A, B) = (B, A)`, a
  `for` variable, a pattern parameter.
* `|` (or) sub-patterns cannot bind: a name inside an alternative would
  exist only on the paths that took it, so any binding there is a
  `SyntaxError` (`a | _`, `5 | a`, `Ok(x) | Err(x)`). Write literals,
  type names and `_` inside `|`, and one arm (or one pattern) per binding shape.
* `Array` patterns require an exact length unless a `...rest` element
  is present; objects do not require exact key sets — extra keys are
  ignored.
* An object pattern's `...rest` is a newly-allocated `Object` of the entries
  whose key no entry of the pattern names, in their order. Its keys are
  immutable, as an object literal's are, and its values are shared with the
  subject. It matches a plain `Object` only: a class instance or a handle (a
  view, a `SharedBuffer`, a channel end) does not match a pattern with a
  `...rest` (a `match` arm falls through, a destructuring raises
  `ValueError`).
* The rest array is a newly-allocated `Array` with elements from the
  subject shallow-copied; mutating it does not affect the subject,
  but mutating a reference-typed element mutates the shared object.
* The `match` subject is evaluated exactly once.

### Arm bodies

An arm body is normally a single expression. To run several statements,
write a brace **block** — the arm evaluates to the block's last
statement value:

    let kind = match tok {
      '+' => { let p = prec(tok); register(p); "op" },
      _   => "atom",
    }

A block arm is its own scope: pattern bindings and any `let` inside it are
visible only within the arm, and a `defer` fires when the arm's braces
close (LIFO, before the arm value is consumed). `return` / `break` /
`continue` inside a block arm behave as they would anywhere — and still run
the arm's pending defers on the way out.

An arm that does nothing *but* transfer control needs no block, since all
four control-transfer forms are expressions (§12):

    match tok {
      ')' => break,
      '!' => throw "unexpected",
      ' ' => continue,
      _   => tok,
    }

The arm parser tries an expression first, so a brace that *is* a valid
literal keeps its literal meaning, not a block:

    match x {
      0 => {},          # empty Object
      1 => {a: v},      # Object literal
      2 => {p, q},      # Object shorthand: {p: p, q: q}
      _ => { f(); g() } # block: runs f() then g(), yields g()'s value
    }

One sharp edge falls out of object **shorthand**: a brace wrapping a single
bare identifier, `{ v }`, is the object `{v: v}`, not a block yielding `v`.
Write `_ => v` (no braces) for that, or `{ v; }` to force a block. Shorthand
reads a lone `{ break }` / `{ continue }` the same way, and since no variable
may be named `break`, that arm raises `NameError` — write the bare
`_ => break`, which is what you meant.

### Exhaustiveness

No static exhaustiveness check is performed. If no arm matches, the
`match` yields `nil`. Add `_ => nil` or a typed fallback explicitly
if that bothers you.

### Type test: `is`

`x is T` is `true` when `x` matches the type pattern `T` and `false`
otherwise, the way a `match` arm `T =>` would; `x !is T` is the
opposite. `T` is one type name, several joined by `|`, each optionally
followed by `?`, or an enum variant `Enum.Variant`:

```culebra
inspect(1 is Long)              # => true
inspect('a' is Long | Float)    # => false
inspect(nil is Long?)           # => true
inspect('a' !is Long)           # => true
```

* It reads as `match x { T => true, _ => false }` (the arms swapped for
  `!is`), so `x` is evaluated once and `T` is resolved the way a type
  pattern is: a class or enum by its name, and a name no type carries
  matches nothing (`1 is Nope` is `false`).
* It sits at the comparison level (§3) and does not chain: `a + b is Long`
  is `(a + b) is Long`, and `a is Long && b is String` combines two
  tests. `(a is Long) == true` needs its parentheses. A unary prefix binds
  tighter than `is`, so `!x is T` is `(!x) is T`: write `x !is T` or
  `!(x is T)`.
* `is` is not a reserved word. It is the operator only after an operand on
  the same line; anywhere else it is an ordinary name.
* The right side is a type pattern and nothing else. To test a value or a
  shape, use `match`.
* It asks what an annotation asks, which is not always what `type_of`
  names: an instance of a class is `is Object`, while its `type_of` is the
  class's name.
* A parameter default is parsed without `is`, so a default that tests a
  type takes parentheses: `fn f(ok = (x is Long))`.

---

## 14. Optional type annotations

Culebra is dynamically typed; type annotations are optional and
enforce their invariant at three specific runtime points:

1. On entry to a function, each parameter's value is checked against
   its annotation.
2. On function return (either fallthrough or explicit `return`), the
   result is checked against the declared return type.
3. On assignment with an annotated target, the RHS value is checked
   against the annotation.

### Syntax

    let x: Long = 10
    let mut s: String = 'hi'
    fn (a: Long, b: Long) -> Long { a + b }

### Recognized type names

    Nil  Bool  Long  Float  String  StringView  Array  Tuple  Set
    Object  Function  Tensor  Any

`Any` always matches. `String` accepts both representations of a
string: an owning `String` and a `StringView` (§18.1), which is what
`slice`, `split`, `lines` and `for` over a string hand back. This holds
for every check — a parameter (a stdlib function's too), a return type,
`let`, a field, `is` and a type pattern. `StringView` accepts only a
view, and `type_of` names the representation.

Unknown type names fail the check and raise `TypeError`. Class names
declared with `class C { ... }` are also valid annotations and accept
any instance of that class. An enum name
accepts any of its variants, a variant name accepts that variant of any
enum, and the qualified `Enum.Variant` accepts only that enum's — see
"Sum types".

An error's kind (`TypeError`, `IOError`, ... — §15) is a type name too,
and accepts an Object carrying that kind.

The name of a built-in type (every name in the list above but `Any`)
always means that type. A class, enum, variant or trait of one of these
names, a program's or a library's (`FST.Set`), does not satisfy an
annotation of it: an instance of a program's `class Long` is not a
`Long`, the same answer a field typed `Long` gives, and a multimethod
does not pick an overload by it. Such an instance passes `Object`, or
no annotation. `Function` also accepts an instance with a `__call__`
method. A constructor pattern names such a variant or class by its
name: `Long(n) =>` matches the variant `Long` of an
`enum Json { Long(Long), ... }`.

A type name starts with an uppercase letter: an annotation naming a
class declared as `class point` does not parse. The same first letter is
what tells a type from a binding in a `match` pattern (§13).

### Union types

An annotation may list alternatives separated by `|`. The runtime
check accepts the value when it matches **any** alternative.

    fn show(x: Long | Float) -> String { to_string(x) }
    show(1)      # → '1'
    show(2.5)    # → '2.5'
    show("hi")   # !! TypeError

    fn lookup(k: String) -> Long | Nil {
      if k == "answer" { 42 } else { nil }
    }

Union annotations are valid wherever a single type annotation is —
parameters, return types, and `let` / `let mut` declarations:

    let id: Long | String = "u-42"
    let mut count: Long | Nil = nil
    count = 0           # OK: re-check is *not* run on reassignment

Whitespace around `|` is tolerated (`Long|Float`, `Long | Float`).
Class names compose with primitives (`Square | Circle`,
`String | Nil`). Single-alternative annotations remain unchanged in
behavior — `Long` and `Long|` are not equivalent (the latter is a
parse error).

`Object` inside a Union is a **catch-all for class instances**
(any value a class built), not for every value: primitives
fall through it. So `Long | Object` accepts a Long *and* any class
instance, but a String still fails. Use `Any` if you want to accept
everything.

If any alternative is an **undeclared class name**, the runtime
treats it the same as a class annotation that no instance can
satisfy — the alt simply never matches, so it's effectively dead.
Other alternatives in the Union still match normally.

Multimethod dispatch ([§20](#20-multimethods)) understands Union
parameter annotations by scoring each alternative and taking the
best match — `fn area(s: Square | Circle)` dispatches on either
exact class. A bare concrete type outranks any Union that contains
it: defining both `fn pick(x: Long)` and `fn pick(x: Long | Float)`
routes a Long arg to the concrete `pick`, while a Float still goes
through the Union version.

### Optional types (`T?`)

A trailing `?` on a type name is sugar for `T | Nil` — it makes nil an
accepted value while still enforcing the base type for non-nil values.

    fn id(x: Long?) -> Long? { x }
    id(5)      # → 5
    id(nil)    # → nil
    id("s")    # !! rejected (not Long, not nil)

`?` works on any type name, including Generic outers (`Array<Long>?`)
and in `let` / parameter / return annotations (`let a: String? = nil`).
Introspection canonicalizes it to the Union form: `fn.params[0].type`
of `x: Long?` reads `"Long | Nil"`. Pair with the null-safe operators
below (`?.`, `?[]`, `!!`, `??`, `??=`) for ergonomic nil handling.

### Function types (`fn(T) -> U`)

The bare `Function` type accepts any callable. To document a
higher-order parameter's *shape* — what it takes and returns — write a
function type: `fn(T1, T2) -> R`.

    fn apply(f: fn(Long) -> Long, x: Long) -> Long { f(x) }
    apply(|n| n * 2, 21)        # → 42

    fn make_adder(n: Long) -> fn(Long) -> Long { |x| x + n }
    let add5 = make_adder(5)
    add5(37)                    # → 42

The parameter list may be empty (`fn() -> String`), hold several types
(`fn(Long, Long) -> Long`), or nest (`fn(fn(Long) -> Long) -> Long`).
A callable class instance (one with a `__call__` method) satisfies a
function type just like a closure does:

    class Doubler { new() {} __call__(n) { n * 2 } }
    apply(Doubler.new(), 21)    # → 42

Like Generic element types, the parameter and return types are
**documentation in the MVP** — the runtime checks only that the value
is callable, not its arity or the types it actually accepts. A
non-callable is rejected:

    apply(99, 21)               # !! ... expects fn(Long) -> Long

The return is a single type, so a top-level `|` after `->` belongs to
the surrounding Union: `fn(A) -> B | C` parses as `(fn(A) -> B) | C` (a
Union of *a function returning B* and *C*). An optional **return** uses
`?` on the return type — `fn(A) -> B?` is a function whose result is
`B | Nil`; the function itself is still required:

    fn run(f: fn(Long) -> Long?) -> Long { f(0) ?? -1 }
    run(|n| nil)                # → -1
    run(nil)                    # !! TypeError (a function is required)

Multimethod dispatch ([§20](#20-multimethods)) treats a function-type
parameter like `Function`: a closure or `__call__` instance routes to
the `fn(...) -> ...` overload, while a concrete type (`Long`) routes to
its own overload.

### Generic types

A type name may carry type parameters in angle brackets:
`Array<Long>`, `Array<Array<Long>>`, `Array<Long | Float>`. Nesting
is supported, and Generic args may themselves be Unions. The only
built-in container type today is `Array`; other Generic outer names
(`Box<T>`, `Pair<K, V>`, ...) come from user-declared classes
(see "Generic class declarations" below).

    fn first(xs: Array<Long>) -> Long { xs[0] }
    fn lookup(k: String) -> Array<Long> | Nil { ... }

**Element-level runtime checks are no-ops**: only the outer type is
checked at the boundary — verifying the element type would mean walking
the collection on every call. The args exist for documentation and for
multimethod
dispatch tie-breaks.

    fn first(xs: Array<Long>) { xs[0] }
    first([1, "two", 3])   # OK — element type is not enforced

Whitespace inside `<>` is tolerated and canonicalized:
`Array < Long >`, `Array<  Long  >` and `Array<Long>` all surface
as `"Array<Long>"` in `fn.params[i].type`.

Multimethod dispatch tie-break: a Generic param is more specific
than its bare outer-only form. With both
`fn show(xs: Array)` and `fn show(xs: Array<Long>)` defined, an
`Array` arg routes to the Generic version.

#### Where class declarations may appear

Classes are top-level constructs. `class C { ... }` is rejected
when it appears directly inside another class's body — declarations
must live at top level, or inside a fn / lambda / lexical-scope
(`{ ... }`) block that re-opens a fresh scope. The restriction
keeps the mental model flat; namespacing is handled by `import`
and `export`, and inner helpers by free functions / UFCS.

    class Bad {
      m() {
        class Inner { ... }       # !! SyntaxError
      }
    }

    # OK — fn body is a scope boundary
    fn make_inner() {
      class Inner { ... }
      Inner.new()
    }

#### Generic class declarations

A class can declare type parameters:

    class Box<T> {
      new (v: T) { self.v = v }
    }

    class Pair<K, V> {
      new (k, v) { self.k = k; self.v = v }
    }

An unbounded type parameter is documentation — it makes method
signatures readable but the runtime sees it as `Any`. A *bounded*
parameter (`<T: Comparable>`) is enforced; see "Bound constraints"
below. The class is bound under the outer name (`Box`, `Pair`), and
instances carry the outer class tag:

    let b = Box.new(42)
    type_of(b)              # → 'Box'

Annotations referring to a Generic class use the same `<...>`
syntax as built-in Generic types and behave the same way (outer
match):

    fn unbox(b: Box<Long>) -> Long { b.v }

#### Bound constraints

A type parameter may carry a bound — a trait the bound type must
conform to: `<T: Comparable>`. The bound applies on both free
functions and classes, and is enforced at the call boundary: a value
that does not conform to the bound is not a valid argument for that
parameter. Inside the body, the bound's default methods are available
on object arguments (`a.gt(b)` for a `Comparable` class).

    class Money {
      new(amount) { self.amount = amount }
      cmp(other) { self.amount - other.amount }   # conforms to Comparable
    }
    fn pick_max<T: Comparable>(a: T, b: T) {
      if a.gt(b) { a } else { b }                 # gt is a Comparable default
    }
    pick_max(Money.new(10), Money.new(25)).amount   # → 25
    pick_max([1], [2])                              # !! no matching method

Bounds are *lowered to the bound trait* at declaration time, so they
reuse the ordinary trait-conformance machinery. Three consequences:

* **Dispatch specificity** sits at the trait level: a concrete
  overload beats a bounded one, and a bounded one beats an unbounded
  `<T>` catch-all.

      fn rank(x: Long) { "concrete" }
      fn rank<T: Comparable>(x: T) { "bounded" }
      fn rank<T>(x: T) { "unbounded" }
      rank(5)     # → "concrete"   (exact type)
      rank(1.5)   # → "bounded"    (Float conforms to Comparable)
      rank([1])   # → "unbounded"  (Array conforms to neither)

* **Lenient unification**: a type parameter that appears in several
  positions (`a: T, b: T`) checks the bound at *each* position
  independently — repeated `T` is not forced to a single concrete
  type. A function taking `(a: T, b: T)` accepts `(1, 2.0)` (both
  `Comparable`).

* The bound enforces conformance, but the **primitive method-surface
  limitation** still applies: `a.gt(b)` only dispatches when `a` is an
  object. For primitive arguments use the native `<` / `>` operators
  in the body instead.

An unbounded `<T>` accepts any argument (it lowers to `Any`); it
exists to name a parameter and to lose to more specific overloads.

A **composite bound** `<T: A + B>` requires the argument to conform to
**all** parts (the all-of dual of a Union). Spacing is tolerated
(`<T:A+B>` works too).

    fn both<T: Hashable + Stringer>(x: T) { x }
    both(5)        # OK — Long conforms to both
    both([1, 2])   # !! Array is Stringer but not Hashable -> rejected

#### A type parameter's scope

A type parameter is in scope through its whole declaration, not only
its signature: a `let`'s annotation in the body, a nested function or
lambda, a nested class's field and a `match` type pattern all read `T`
as the parameter, lowered the same way (an unbounded `T` checks as
`Any`, a bounded one as its bound), whatever else is called `T`. `T?`
is `T | Nil` there as anywhere. A nested declaration's own `T` shadows
the enclosing one. A field's annotation reads `T` the same way, so in
`class Box<T: Float> { v: T }` the field `v` is a `Float` field: it
starts as `0.0`, and a write of anything but a `Float` is a `TypeError`.

```culebra
fn pair_up<T>(a: T) {
  let keep = fn (b: T) -> T { b }
  let first: T = a
  [first, keep('x')]
}
inspect(pair_up(1))          # => [1, 'x']
```

#### Known limitations

* Two overloads sharing an outer Generic name (`fn show(xs:
  Array<Long>)` vs `fn show(xs: Array<String>)`) both score
  4 in dispatch — calls with an Array arg are reported as
  ambiguous. Resolves naturally once element-level checks ship
  (Phase 2b).
* Type parameters in introspection: `fn.params[i].type` reports
  the declared form (`T`, `Array<T>`) for readability, but the
  runtime type check only sees the outer / `Any`. Don't rely on
  introspected `T` as a real type for further dispatch decisions.

#### Planned (Phase 2b)

* Expression-position type args (`Box<Long>.new(42)`) — the parser
  currently reserves `<...>` for type-annotation contexts only.
* Opt-in element runtime check.
* Class declarations inside another class's body (currently a
  SyntaxError, see "Where class declarations may appear" above).

### Nil and annotations (null-safety policy)

Culebra keeps `nil` universal but lets annotations opt into runtime
null safety, in three tiers:

* **No annotation** — anything goes, including `nil` (the default
  dynamic behavior).
* **`T` (non-optional)** — `nil` is *rejected*. A function parameter
  typed `x: Long` will not accept `nil` (the call is reported as a
  dispatch/type error); a `let x: Long = nil` raises a type error.
* **`T?` (optional)** — `nil` is *accepted*, and the base type is still
  enforced for non-nil values (`x: Long?` takes a Long or nil, but not
  a String).

This is a **runtime** policy — there is no static null checker (by
design). The null-safe operators pair with it:
`?.` / `?[]` navigate possibly-nil values, `!!` asserts non-nil
(raising `NilError`), and `??` / `??=` supply or store fallbacks.

There is no `late` / `lateinit` keyword: in static languages that
feature exists to satisfy a *static* non-null checker for deferred
initialization, which culebra does not have. Use a plain (nullable)
field and assert with `!!` at the use site, or guard with `??`. For
lazily-computed / memoized fields, the idiom is a nil-checked accessor
method — `self._data ??= load()` works directly (`??=` supports
`obj.key` targets, not just simple variables):

    class Cache {
      new() { self._data = nil }
      data() {
        self._data ??= load()
        self._data
      }
    }

### Where annotations are *not* checked

* Arithmetic / boolean operators check their own operand types;
  annotations on local intermediates do not add extra coverage.
* Object property values have no annotation slot — a property an
  object grows outside a class declaration is unconstrained. A class's
  declared field is the exception: its annotation is checked on every
  write (§10), except `String` (and an annotation that admits it), which
  is not checked.
* Array element types are not tracked.
* `mut x: T` on a local, or a `mut` parameter, does not re-check on
  later reassignment — the check happens once at the annotated
  declaration, or at the call.

Annotations are primarily a **documentation and boundary check**
feature, not a type system.

### What a primitive-typed parameter settles

A parameter annotated with one of the primitive type names — `Long`,
`Float`, `Bool`, `String`, `Array`, `Object`, `Set`, `Tuple` — is checked
on entry, so every read of that name in the body already satisfies it.
The compiler takes that as given: a built-in method call on such a
parameter resolves to the one receiver its type names instead of testing
which of the several types sharing that method name it holds, and
arithmetic on a `Long` or `Float` parameter drops its operand tests. The
answer is identical either way; the annotation only saves asking.

Two annotations settle nothing. A `mut` parameter can be reassigned, and
that is not re-checked (above). `Function` is satisfied structurally — a
class instance with a `__call__` passes it — so it does not name one kind
of value. A class name settles the class, not the representation; §10
covers what that gives a reader.

```culebra
fn width(s: String) {
  s.size()
}

inspect(width('hello'))          # => 5

# the entry check is what settles it, and it still refuses the rest. A
# typed parameter is an overload signature, so the refusal is a
# DispatchError.
# !! DispatchError
width(42)
```

```culebra
# a `mut` parameter promises nothing about later reads: the reassignment
# is not re-checked, so the body sees whatever it was given
fn swapped(mut s: String) {
  s = 42
  type_of(s)
}

inspect(swapped('x'))            # => 'Long'
```

### What a class-typed name lets a reader assume

A name whose declared class is known — a parameter or a `let` whose
annotation names it, `self` inside that class's own members, or the next
step of a chain through a class-typed field — is checked where it is
bound (a class-typed field by its own write check, §10, so the next step
holds an instance of the class or `nil`), and that class's scalar-declared
fields are checked on every write, so a read of one of *those* fields
through that name knows what it will find. The compiler uses that: `p.x`
where `p: Point` and `Point` declares `x: Float` compiles as the read of a
`Float`, with no question asked of the value. A field declared anything
else is read the ordinary way, since its type does not settle one tag. A
`mut` binding takes no such promise: its reassignment is not re-checked,
so there is nothing to read the declaration off.

The entry check tests what built the value, not what it looks like: a
class's name lives on the meta every one of its instances reaches, and an
ordinary Object cannot acquire one by carrying a field. So an Object that
names a class is refused where it is passed, before any field is read. The
read keeps a check of its own for the receivers no entry check saw — a
method value moved onto a foreign object reads `self.x` the same way — and
it names the field and the type rather than answering with a value of the
wrong kind. For the same reason `remove` refuses a checked field: a field
that can vanish is no contract. A field declared `String`, or nothing at
all, is removable, since nothing was promised about it.

The entry check goes by the class's name. Where a program gives one name to more
than one class (one at the top level and another inside a function, or its
own `Vector2` beside the stdlib's), an instance of any of them passes it,
so the name settles only the fields all of them declare with the same
type, and any other field is read the ordinary way. A name that an enum,
an enum variant, a trait, a built-in type, one of the stdlib's ordinary
classes or an error kind (§15) also carries settles none. A class's own members read `self` by their own
declaration either way.

```culebra
class Point {
  x: Float
  new(x) {
    self.x = x
  }
}

fn scaled(p: Point) {
  p.x * 2.0
}

inspect(scaled(Point(1.5)))            # => 3.0

# An Object that merely names the class is not one, so it never binds the
# parameter.
# !! DispatchError
scaled({class: 'Point', x: 'not a float'})
```

### Sum types (`enum`)

An `enum` declares a sum type — a fixed set of variants, each
optionally carrying positional payload. Generic parameters are
supported.

    enum Result<T, E> {
      Ok(T),
      Err(E),
    }
    enum Color { Red, Green, Blue }      # nullary variants
    enum Shape { Circle(Float), Rect(Float, Float), Origin }

Each variant lowers to a **variant-as-class**: the enum name is bound
as a namespace, and constructing a value goes through it. Payload
variants are constructors; nullary variants are singleton values.

    let r = Result.Ok(5)        # payload variant — call the constructor
    let c = Color.Red           # nullary variant — a singleton value
    let s = Shape.Rect(3.0, 4.0)
    Result.Ok                   # the constructor is a first-class value

A variant instance is tagged with both the variant name and the parent
enum name, so type annotations / patterns match at either level:

    fn handle(r) {
      match r {
        Ok(x)  => x,            # constructor pattern, binds payload
        Err(e) => -1,
      }
    }
    match v {
      x: Ok      => "the Ok variant",     # variant type pattern
      x: Result  => "some Result",        # enum type pattern (any variant)
      _          => "other",
    }

Without the binding, the type name stands alone: `Ok => …`,
`Result => …`.

A bare variant name names the variant, not the enum: where two enums
each declare an `Ok`, `Ok(p)` and `x: Ok` take either. Qualify it to
pin the enum — `Result.Ok(p)` as a pattern, `x: Result.Ok` as a type —
and both halves are checked. Naming the enum alone (`x: Result`) takes
any of its variants.

Payload is positional and reachable as `_0`, `_1`, … (`r._0`), though
constructor patterns are the idiomatic accessor.

A variant is a value, and nothing writes to one: assigning a payload
field raises `immutable property '_0'`, giving it any other member
`cannot add property 'x' to an enum variant`, and removing one raises
too, each an `ImmutableError`. A nullary variant is a single value
shared by every use, so a write would show wherever it is read. Where
the source shows the target is a variant (`Color.Red.x = 1`, or a name
bound once to `E.V` or `E.V(...)` and never reassigned), the program is
refused before it runs, and `culebra lint` reports it; anywhere else the
write raises when it runs.

```culebra
enum Shape {
  Circle(Float),
  Origin,
}
grow = fn (s) {
  s._0 = 2.0
}
println(try {
  grow(Shape.Circle(1.0))
} catch e {
  e.message
})  # => immutable property '_0'
```

```culebra
# !! cannot add property 'x' to an enum variant
enum Color {
  Red,
}
Color.Red.x = 1
```

A variant prints the way it is written — in interpolation, `println`,
`to_string()` and `inspect` alike. `type_of` names the variant, and
`class_of` answers with the enum object itself, so `class_of(v) == Shape`
asks which enum a variant belongs to:

    "{Color.Red}"                     # 'Color.Red'
    inspect(Shape.Rect(3.0, 4.0))     # Shape.Rect(3.0, 4.0)
    type_of(Shape.Origin)             # 'Origin'
    class_of(Shape.Origin) == Shape   # true

A variant is `Eq` and `Hashable` by construction — its identity is the
enum, the variant, and each payload field — so it is an `Object` /
`Set` key and a `hash(v)` argument as-is, with no `@derive`. A payload
variant is a valid key exactly when
its payload is: `Shape.Rect(2.0, 3.0)` is, `Result.Ok([1, 2])` raises
the Array's own `unhashable type` TypeError. Same-named variants of two
enums are two keys.

    mut hits = {}
    hits[Color.Red] = 1
    hits[Shape.Rect(2.0, 3.0)] = 6
    Set(Color.Red, Color.Green, Color.Red).size()   # → 2

#### Notes and limitations

* The canonical sum-type style is an untyped parameter plus a `match`:
  `fn area(s) { match s { Circle(r) => ..., ... } }`.
* Multimethod dispatch keys at any of the three levels: `fn f(x:
  Result.Ok)` takes only that enum's `Ok`, `fn f(x: Ok)` any enum's,
  and `fn f(x: Result)` every variant of the enum. The most specific
  one declared wins, and the enum name outranks an `Ok | Err` union of
  the same variants.
* No methods-in-enum block (use free functions + UFCS), no named
  payload fields, no explicit discriminant values, and no static
  exhaustiveness check (a non-matching `match` yields `nil`).
* Nullary variants are matched with a type pattern — `Origin`, or
  `o: Origin` to bind the value — not a parens-free constructor pattern.

### Traits and protocols

A `trait` declares a named contract — the set of methods a value
must provide to be treated under that name in dispatch and Generic
Bound positions.

    trait Greeter {
      hello() -> String
    }

**Structural conformance**: any class whose methods cover the trait's
required ones (name + arity) automatically satisfies the trait —
no `impl Foo for Bar` block needed: conformance is decided by the
methods a class actually has. A function an instance holds in a field
counts too, for that instance alone, since a call reaches it first: two
instances of one class can answer differently.

    class Bob {
      new(name) { self.name = name }
      hello() { "hi, {self.name}" }
    }

    fn greet(x: Greeter) { IO.inspect(x.hello()) }
    greet(Bob.new("Alice"))                # → "hi, Alice"

A class missing required methods is rejected at the dispatch
boundary (DispatchError).

#### Default methods

A trait method may carry a body. Conforming classes inherit it for
free; defining the same name on the class overrides:

    trait Counter {
      current() -> Long
      next() -> Long { self.current() + 1 }     # default
    }

    class Zero {
      new() {}
      current() { 0 }
    }
    Zero.new().next()                # → 1 (default)

    class Five {
      new() {}
      current() { 5 }
      next() { 99 }                  # override
    }
    Five.new().next()                # → 99

A default is a method the conforming class inherits, so it ranks with
the class's own methods: only an own property or a declared method
outranks it, and it outranks everything the runtime supplies for an
object — the `Object` built-in methods (`size`, `keys`, ...), the
synthesized `parameters()`, and the duck-typed iterator method set.

The runtime reaches a default wherever it calls a method by its name,
as it reaches the class's own: an operator's method (`__add__`,
`__mul__`, `__neg__`, `__lt__`, `__eq__`, `__index__`, `__setindex__`,
`__call__`, ...), `__str__` when the value is shown, `hash` and `eq`
when it is a key, `cmp` when it is ordered, and `iter` when a `for`
walks it:

    trait Scaled {
      k() -> Float
      __mul__(x) { self.k() * x }
      __str__() { "x{self.k()}" }
    }
    class Twice {
      new() {}
      k() { 2.0 }
    }
    Twice() * 3.0                    # → 6.0
    "{Twice()}"                      # → "x2.0"

The names that say what a value is or when it is done with — `next`,
`has_next` and `dispose` — are the exception: a default of one
of those names is a method like any other, called by name (`x.next()`),
but the runtime never calls it for the class. A class is an iterator,
or runs a `dispose`, only by defining that method itself,
so a trait whose `next()` means something else (the `Counter` above)
does not make its classes iterators. The release hook goes further: a
class releases by its own `__drop__` and never by a default, and that
name means nothing else, so a trait that gives `__drop__` a body is
refused where it is declared (`DropContractError`). A trait may still
require it (`__drop__()` with no body).

Names that answer one question count as one: `__eq__`, `eq` and `hash`
(equality, and the hash that must agree with it), and `__lt__`, `__le__`
and `cmp` (order). A class that has a method of any name of a group,
written or supplied by `@derive` or `@value`, answers that question
itself, so the runtime takes none of the group from a default (a data
field of the name itself shadows that one default, as it does any
method): a class with its own `eq`
compares with it even where a trait supplies `__eq__`, and with no
`hash` of its own it is no key. Called by name, a default is still the
method of that name (`x.__eq__(y)`).

A trait that requires no method is one every class conforms to, so its
defaults reach every class instance in the program, operators included,
and every value the runtime makes of a class of its own too (a range, a
generator).

Two traits may each supply a default of the same name. A class that
conforms to both and does not define that name itself has no one
default to inherit, so reaching it raises `DispatchError` (`ambiguous
default`), and defining the method on the class settles it:

    trait Left {
      left_req()
      side() { 'left' }
    }
    trait Right {
      right_req()
      side() { 'right' }
    }
    class Both {
      left_req() { 1 }
      right_req() { 2 }
    }
    Both().side()     # DispatchError: ambiguous default `side`: ...

The error is raised where the name is asked for: at the operator, the
call, the `for` head or the read. Only asking whether there is one
raises nothing: an instance two traits supply a `__call__` to is a
`Function` to `is`, a type pattern and a parameter type, and calling it
raises.

A trait declares each method name once. Two same-name methods are a
`SyntaxError`: the contract and the default bodies are keyed by name,
so a trait has no overload set to merge them into (a class does — see
"Method overloading").

A trait declaration takes effect when it runs, like a `class`: a trait
inside a branch that is never taken registers nothing, and re-declaring
a name replaces the earlier contract and defaults outright.

#### Built-in traits

The runtime ships eight foundational traits as a preamble — they
are visible without `import`:

| Trait | Required | Defaults |
|---|---|---|
| `Stringer` | `to_s() -> String` | — |
| `Eq` | `eq(other) -> Bool` | `neq` |
| `Comparable` | `cmp(other) -> Long` | `lt`, `le`, `gt`, `ge` |
| `StringLike` | `to_string_view() -> StringView` | — |
| `Hashable` | `hash() -> Long` | — |
| `Iterator` | `has_next() -> Bool`, `next() -> Any` | `dispose` (does nothing) |
| `Iterable` | `iter() -> Iterator` | — |
| `Dir` | `read(path) -> String`, `list_dir(path) -> Array`, `exists(path) -> Bool`, `is_file(path) -> Bool`, `is_dir(path) -> Bool` | `files`, `glob`, `size`, `read_at`, `copy_to` |

An Object literal has no class and conforms to none of these,
whatever members it carries.

Three of them are declared only in a program that can use their
defaults, which keeps the defaults out of every other program. `Eq` and
`Comparable` come in when the program names the trait or calls one of
its defaults (`neq`; `lt`, `le`, `gt`, `ge`): the operators use a class's
own `eq` and `cmp`, so nothing else reaches a default. `Dir` comes in
where a value of it can exist, since the library calls its defaults on
one (`Compress.zip` asks for `files()`): in a program that names `Dir`,
or names all five of its required methods (as a class that defines them
does, in any module the program imports), or runs where a wrapped C++
class has all five. The REPL counts every line entered so far. A name
that exists only at run time is what these rules do not see: a default
called under a computed name (`obj['n' + 'eq'](x)`), or a Dir value that
gets the five only under computed names (`obj['re' + 'ad'] = ...`), in a
program that names none of them, finds no default, and the call raises
the `TypeError` any missing method does.

A class with only `cmp` automatically gets the six-way comparison
suite; a class with `eq` gets `neq`; a class with `to_s` is
displayable wherever a `Stringer` is expected. `StringLike` accepts
any byte-readable string value at API boundaries — `String` and
`StringView` both conform out of the box. `Hashable` is the
contract `Object` / `Set` keys check at insertion: a user class
becomes a valid key by defining `hash()` (returning `Long`) and
`eq(other)`. An enum variant conforms to `Eq` and `Hashable` without
either — see "Sum types".

A key's hash is taken as the key goes into an Object or a Set, and is
stored with it. That puts two promises on a key's class: keys equal by
`eq` return the same `hash()`, and a key's hash does not change while
it is stored. From then on the container works from the stored hash —
iterating, copying with `{...obj}`, `==`, display and the Set
operations (`union`, `intersect`, `diff`, `sym_diff`, `subset`,
`superset`) never call `hash()` on a stored key. Neither does sending
the container to another isolate: what arrives keeps each key's stored
hash, and the receiving side calls no `hash()` or `eq()` to rebuild it
([stdlib §12](stdlib.md#12-isolate)). A key changed while
stored, so that its hash changes, keeps its entry: `size()`, `keys()`
and `for` still see it. A lookup with that key (`obj[k]`, `has`,
`contains`, `remove`) hashes it again, and no longer finds it:

```culebra
class Id {
  new(n) {
    self.n = n
  }
  hash() {
    self.n
  }
  eq(o) {
    self.n == o.n
  }
}
let k = Id.new(1)
mut d = {}
d[k] = 'one'
k.n = 2
inspect(d.size())  # => 1
inspect(d.has(k))  # => false
```

`Iterator` + `Iterable` formalize the for-in protocol. A class that
exposes `iter() -> Iterator`,
`has_next() -> Bool`, and `next() -> Any` is iterable and works
with every pipeline method (`map` / `filter` / `take` / `collect` /
...). `has_next()` is required to be idempotent on repeat calls —
runtime wrappers cache one lookahead so a `has_next()` peek doesn't
consume the next value. `next()` may yield any value including
`nil` (nil terminator designs lose this); pairing with `has_next()`
is the contract for end-of-stream detection.

Built-in primitives also conform via a hard-coded table — no
class wrapper required:

| Primitive | Stringer | Eq | Comparable | StringLike | Hashable | Iterable |
|---|:---:|:---:|:---:|:---:|:---:|:---:|
| Nil / Bool | ✓ | ✓ (Bool) | ✓ (Bool only) | — | ✓ | — |
| Long / Float | ✓ | ✓ | ✓ | — | ✓ | — |
| String / StringView | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ |
| Tuple | ✓ | ✓ | ✓ | — | ✓ | ✓ |
| Array / Set | ✓ | ✓ | — | — | — | ✓ |
| Object (bare literal) | ✓ | ✓ | — | — | — | ✓ |
| Tensor | ✓ | ✓ | — | — | — | — |
| Function | ✓ | — | — | — | — | — |

So `fn show(x: Stringer) { to_string(x) }` accepts `show(42)` and
`show([1, 2, 3])` without requiring a class wrapper. Note that
trait method calls (`x.to_s()`) only resolve on class instances —
primitives have no method-dispatch surface, so the trait reaches
them via `fn` boundaries (`fn show(x: Stringer)`), not via the
`.method()` syntax. The same pattern applies to `Hashable`:
primitives go through the `hash(v)` global builtin (companion to
`to_string`); class instances also accept the direct `x.hash()`
call. For Hashable user classes used as Object / Set keys the
matching `eq(other)` method is required so the container's
equality check stays consistent with the hash. An `eq` may change the
very Object or Set being looked up (directly, or through a `__drop__` it
lets run); the lookup then starts over, so its answer holds of the
container as it was at some point during the call.

#### Generic Bound

A type parameter may carry a single trait as its bound, declared
inline:

    fn min<T: Comparable>(a: T, b: T) -> T {
      if a.lt(b) { a } else { b }
    }

The bound is **enforced** at the call boundary (no compile-time
check; culebra's type checks are runtime) — see "Bound constraints"
under Generic types for the full semantics (lowering, dispatch
ordering, lenient unification). A composite bound `<T: A + B>` is
also supported — the argument must conform to **all** parts (the
all-of dual of a Union). `where` clauses are not planned (the inline
form already covers the cases).

#### Dispatch tie-break

A trait param scores between Object and concrete in multifn
dispatch: a method with `x: Pri` wins over a method with
`x: Stringer` when the arg is a Pri instance; `x: Stringer` is
chosen when only the trait path matches.

#### Trait inheritance

A trait may declare supertraits after a colon: `trait Ord: Eq`,
`trait Both: Eq, Show`. The supertrait's methods are flattened into
the subtrait, so a value conforming to `Ord` must supply **both**
`Eq`'s and `Ord`'s required methods. This works transitively
(`Done: Ord` pulls in `Eq` too) and a supertrait's *default* methods
become available on the subtrait.

    trait Eq  { eq(other) -> Bool }
    trait Ord: Eq { cmp(other) -> Long }   # conforming to Ord needs eq + cmp

    fn sorted<T: Ord>(xs: Array<T>) { ... }

Supertraits must be declared before the trait that inherits them
(declaration order resolves the flatten). Because conformance for
built-in primitive types is name-based (a hard-coded table), trait
inheritance affects **structural (class) conformance** only — a
primitive does not retroactively satisfy a user trait via its
supertrait.

#### Deriving methods (`@derive`)

The `@derive(...)` class decorator generates standard conformance
methods automatically, so a data class doesn't have to spell out
boilerplate `eq` / `hash` / `to_s` / `cmp`. Four names are derivable,
each mapping to one method:

| Derive | Generated method | Behavior |
|---|---|---|
| `Eq` | `eq(other)` | true when `other` is the same class with the same data fields, each equal as a key |
| `Hash` | `hash()` | combines the class name and each data field's hash |
| `Show` | `to_s()` | `"ClassName(f1, f2, ...)"` with each field's value repr |
| `Comparable` | `cmp(other)` | lexicographic over data fields, in declaration order |

    @derive(Eq, Hash, Show, Comparable)
    class Point {
      new(x, y) { self.x = x; self.y = y }
    }

    let a = Point.new(1, 2)
    let b = Point.new(1, 2)
    a.eq(b)            # → true
    a.hash() == b.hash()   # → true
    a.to_s()           # → "Point(1, 2)"
    a.cmp(Point.new(1, 3)) # → -1

Because `@derive` only supplies the trait's *required* method, the
trait defaults follow automatically: deriving `Eq` gives you `neq`,
and deriving `Comparable` gives you the full `lt` / `le` / `gt` / `ge`
suite. Deriving `Eq` + `Hash` makes the class usable as an `Object` /
`Set` key.

The generated methods are **reflective** — they walk the instance's
own data fields at call time (skipping methods and the internal class
tag), so they stay correct as fields change. Details:

* **User definitions win.** A derived method whose name the class
  already declares is skipped, so you can derive most and hand-write
  one (e.g. `@derive(Eq, Hash)` plus a custom `to_s`).
* **`@derive` is compiler-recognized**, not a function — `Eq` / `Hash`
  / `Show` / `Comparable` are the only accepted names (anything else is
  a SyntaxError). It composes with regular decorators on the same class.
* **Classes only.** An enum's variants are `Eq` and `Hashable` by
  construction, so `@derive` on an `enum` is a SyntaxError.
* **Nominal:** derived `eq` requires the same class tag, so two classes
  with identical fields never compare equal.
* **A derived `eq` states no equality.** It says the instances match
  by their fields, the way an enum variant's do. As keys they match
  strictly by type (`1` and `1.0` are two different keys), which is
  what lets `eq` agree with `hash` and the class be a key at all. Under
  `==` they compare by structure — fields by `==`, which mixes `Long`
  and `Float` by value — exactly as a class with no `eq` does, so
  deriving `Eq` to become a key does not narrow `==`. The two differ
  only where a field's key identity differs from `==`: for a mixed pair
  (`P(1) == P(1.0)` is true while `P(1)` and `P(1.0)` stay two keys),
  and for `NaN` (`P(Math.nan) == P(Math.nan)` is false while the two are
  one key).
  An `eq` or `__eq__` the class writes is stated, and `==` follows it as
  usual.
* **`cmp` ordering** compares each field pair exactly as `<` does: equal
  fields (by `==`) move on to the next, and the first unequal pair decides.
  So a field that is a Tuple, or an instance of a class with its own
  `cmp` / `__lt__`, orders as it would standing alone. A pair `<` refuses
  to order — an Array, an Object with neither method, two different
  types — is the same `cannot compare` TypeError there.
* **A derived `cmp` agrees with `==`.** Both walk the fields by `==`,
  so `cmp(other)` is `0` exactly when `==` holds. It is the key
  relation `eq` that differs, for the reason above.
* **`eq` and `cmp` take `other`**, `hash` and `to_s` take nothing; calling
  one without its argument is the ordinary missing-required ArityError.

#### Limitations (Phase 4 MVP)

* `impl Foo for Bar` block is unsupported — conformance is purely
  structural. (Phase 4+: revisit if explicit conformance is wanted.)
* **Comparable's `lt` / `le` / `gt` / `ge` are not operators**: `<` /
  `<=` / `>` / `>=` reach `__lt__` / `__le__` and then `cmp` (a class's
  own or a default), and `==` reaches `__eq__` and then a stated `eq`
  (*Trait-method fallback*). Comparable's default `lt` / `le` — and a
  class's own override of them — fire only when called as `x.lt(y)`.
* **Self-recursive trait defaults are user responsibility**:
  `trait X { foo() { self.foo() } }` will stack-overflow if a
  conforming class doesn't override `foo`. No depth guard is
  installed yet.
* **JIT trait-default closure refcount**: each declared default
  method is held at +1 in a per-Runtime table. Re-declaring a trait
  releases the displaced bodies, and the rest are released when the
  Runtime is destroyed, so long-running JIT hosts re-compiling many
  sessions do not accumulate them.
* **multifn dispatch overhead**: every call walks the full
  trait_registry × args matrix once per warmup, even for functions
  with no trait-typed parameters. Cache amortizes repeats, but
  ~3 × n_args probes per call show up in hot loops. Phase 4+
  optimization can skip the warmup when no method references a
  trait.
* **JIT trait-default fallback is not IC-cached**: property
  accesses that resolve through a trait default re-walk the
  default table on each call. Hot loops on `instance.default()`
  pay this overhead repeatedly. Phase 4+ adds an inline-cache
  shape for the trait-default slot.
* **AOT trait re-declaration**: each method registers via per-
  method runtime upserts, so re-declaring `trait Eq { eq(other) }`
  after the preamble's `Eq { eq, neq }` leaves `neq` in place.
  REPL / hot-reload contexts should declare traits fully or restart.
* Traits, like classes, may only be declared at top level.

---

## 15. Error handling

### `throw` / `try` / `catch`

Culebra supports user-raised exceptions via `throw` and catching via
`try`/`catch`. The thrown value may be **any** Culebra value.

    throw 'something bad'
    throw {kind: 'io', msg: 'file not found', path: p}

    try { risky() }
    catch e { inspect("error: {e}") }

    try { fetch(url) }
    catch ApiError { retry() }                 # only an ApiError
    catch e: Timeout if e.after > 30 { nil }    # a typed binding, a guard
    catch {kind: 'IOError', message} { log(message) }

Semantics:

* `throw expr` evaluates `expr` and propagates it as a Culebra value
  until caught by the nearest enclosing `try`. It crosses function
  boundaries and propagates through any number of frames.
* `try { A } catch name { B }` evaluates `A` in a fresh scope; on
  `throw` within `A`, `B` is evaluated in another fresh scope with
  `name` bound to the thrown value. The whole `try`/`catch` is an
  expression yielding the value of whichever block ran last.
* What follows `catch` is a pattern, read as a `match` arm's is (§13),
  with an optional `if` guard. So `catch e` and `catch _` accept every
  thrown value, and a clause that tests — a type name (`catch ApiError`,
  `catch e: ApiError`), a constructor (`catch NotFound(path)`), an
  Object shape (`catch {kind: 'IOError'}`), alternatives
  (`catch ApiError | Timeout`) — accepts only what it matches.
* A clause whose pattern opens with `{` keeps its block on the line the
  pattern (or its guard) ends on, since a block opens with `{` too.
* A `try` takes one or more `catch` clauses, tried top to bottom; the
  first that accepts the value runs, and only that one. When none
  accepts it the exception keeps propagating as it was raised, to the
  next `try` out: a thrown value at the position of its `throw`, a
  runtime error with its kind, message and position, an interrupt as an
  interrupt. The clause that takes it there receives the value the
  declining guards saw — for a runtime error, the same error Object.
  The `try` body's scope has ended by then: its `defer`s ran before the
  first clause was tried.
* An exception raised while a clause is being tried — by its guard, say —
  replaces the one being handled, and leaves the `try` like any other.

```culebra
class ApiError {
  new(@status) {}
}
fetch = fn (status) {
  try {
    if status == 0 {
      1 / 0
    }
    throw ApiError(status)
  } catch e: ApiError if e.status == 404 {
    'not found'
  } catch ApiError {
    'http error'
  } catch {kind: 'ZeroDivisionError'} {
    'no status'
  }
}
inspect(fetch(404))  # => 'not found'
inspect(fetch(500))  # => 'http error'
inspect(fetch(0))    # => 'no status'
inspect(try { try { throw 'other' } catch ApiError { 'http' } } catch e { e })
# => 'other'
```
* An uncaught `throw` at the top level is reported with
  `uncaught: ...`, at the position of the `throw` itself, and
  the program exits with status 1. The exception is a caught
  runtime error thrown again (`catch e { throw e }`): it reports as that
  error, `Kind: message`, at the position it was raised.
* `throw` is distinct from `return`: a function's early `return`
  unwinds only that function; a user `throw` travels past enclosing
  functions.
* `throw` is an expression (§12), so it can be the whole of a `match`
  arm (`_ => throw "unexpected"`) with no block around it.

### `defer`

A `defer { BLOCK }` statement registers `BLOCK` to run when the
**enclosing lexical scope** exits, in LIFO order. Defers run on
*every* exit path — normal completion, early `return`, or `throw`.

    fn work() {
      {
        f = open_tmp()
        defer { f.close() }     # fires when this inner block exits
        process(f)
      }                         # ← f.close() runs here
      more_work()
    }

Block scope (not function scope) means:

* An arm of an `if` / `cond` / `?:` is a scope too, so a `defer` in an arm
  fires when the arm ends, not when the enclosing scope does.
* `defer` in a loop body fires on every iteration — matches the
  programmer's intent of per-iteration cleanup.
* `defer` in a conditional block fires only if that block actually ran.
* To tie cleanup to the function, place `defer` at the top of the
  function body (the function body itself is a block).
* Top-level `defer` runs when the program exits — an imported module's
  top-level `defer` too, after the entry module's.

A defer body is code of the function it is written in: `self` and `fn`
there are that function's (in a method, `fn` is the bound method), and
at the top level reading `fn` is a `NameError`. A `return` inside a
defer body exits only the defer closure, not the enclosing function. `throw` inside a defer body aborts that defer and
propagates as a regular exception — after the defers still pending in
the same scope have run, in the same last-in-first-out order: a defer
always runs, whatever the ones registered after it did. If more than one
of them throws, the last throw is the one that propagates. The scope is
then left like any other scope a throw passes through — its bindings are
released, and the enclosing scopes run their own defers on the way out.

```culebra
fn close_all() {
  defer { inspect('file closed') }
  defer { throw 'flush failed' }
  inspect('body')
}
inspect(try { close_all() } catch e { e })
# => 'body'
# => 'file closed'
# => 'flush failed'
```

If the scope was already unwinding from another exception, the defer's
throw **replaces** it: the original is discarded, and the unwind goes on
from that scope outward with the new one, which an enclosing `try` can
catch. A `try` body's own defers run outside the reach of its `catch`,
on the normal exit and the throw exit alike — the next `try` out
receives what they throw:

```culebra
fn close_fails() {
  defer { throw 'close failed' }
  throw 'read failed'
}
inspect(try { close_fails() } catch e { e })  # => 'close failed'
```

### Interruption (Ctrl+C)

Ctrl+C raises a cooperative, catchable `Interrupted` rather than
killing the process outright:

    try {
      serve()                       # long-running loop
    } catch e {
      inspect("shutting down: {e.kind}")   # → Interrupted
      cleanup()
    }

* The running computation stops at the next loop iteration or statement
  boundary and throws `Interrupted`. A tight loop (even `while true {}`)
  is interruptible, as is a wait on `IO.stdin().read()` / `IO.input` (blocking
  on stdin), a blocking `Http` request (connect, response wait, or body
  transfer), or a blocking `Proc.run` / `Proc.all` / `Proc.race` (the child
  is killed) — a single press breaks the wait, not just the second.
* It unwinds like any exception, so `defer` blocks run on the way out.
* If you `catch` it, execution resumes normally — the interrupt is
  one-shot, so a server / REPL can treat Ctrl+C as "cancel the current
  request" and keep going.
* If it reaches the top uncaught, top-level defers run and the program
  exits with status `130` (128 + SIGINT), the conventional code.
* A second Ctrl+C while the first is still pending (a wedged program
  that never reaches a safepoint) force-terminates with the default
  disposition.

In the REPL, Ctrl+C interrupts the running evaluation and returns to the
prompt instead of killing the session (the `Interrupted` is caught by the
read-eval loop); a second press during a wedged eval still force-quits.

To receive Ctrl+C as a value instead of a throw — the graceful-shutdown
pattern for a long-running service — register a channel with `Signal.notify`
(see the stdlib guide's *Signal* section).

The behaviour is identical under the VM, JIT, and AOT binaries.
`Interrupted` carries no source position (`line`/`col` are `0`): the
interrupt is asynchronous, not tied to a particular expression.

### Scope guard pattern

When cleanup must be registered from code that cannot place its own
`defer` (e.g., a callback that wants cleanup at the caller's scope),
a small helper object is enough — the language does not ship a
built-in for it:

    make_guard = fn () {
      mut fns = []
      {
        add: fn (f) { fns.push(f) },
        run: fn () {
          mut i = fns.size() - 1
          while i >= 0 { fns[i](); i = i - 1 }
          fns = []
        }
      }
    }

    process = fn (items) {
      g = make_guard()
      defer { g.run() }
      mut f = nil
      items.for_each(fn (item) {
        if f == nil {
          f = open('out')
          g.add(fn () { f.close() })
        }
        write(f, item)
      })
    }

### Runtime errors

Internal runtime errors (type mismatches, division by zero, missing
properties, ...) surface to user `try`/`catch` as **structured Error
Objects** with four properties:

| Property | Type | Description |
|---|---|---|
| `kind` | `String` | Error category, e.g. `'TypeError'`. See list below. |
| `message` | `String` | Human-readable description. The position is not part of it; read `line` and `col`. |
| `line` | `Long` | 1-based source line of the offending AST node, `0` if unknown. |
| `col` | `Long` | 1-based source column, `0` if unknown. |

An error raised inside the standard library — by a function it writes in
Culebra, or by a native function one of those calls — reports the position
of your call into the library: `line` and `col` never point into library
source. An error raised in a function of yours that the library calls keeps
its own position.

A runtime error also carries `e.trace`, the calls that led to it: an Array
of `{file, line, column, function}` records, innermost first. The first is
where the error was raised (its `line` and `col`), and each one after it is
where that function called the one before. `function` is the name the
function was declared with: `f`, `C.m` for a method, `C.new` for a
constructor, `T.m` for a trait default, `<lambda>` for a function literal,
and `nil` for a module's top level. A `defer` body is part of the function
it is written in. The standard library's own calls are left out, as its
positions are: the call into it is the position of the function that made
it. `file` is the source path relative to the working directory when the
file lies below it, and as written otherwise, the same path a syntax error
names; its separators are `/` on every OS, Windows' included. `trace` is
read as `e.trace` and is not one of the error's keys: printing the error,
`keys()`, `==`, `e['trace']` and a destructuring pattern see the four above.
A `culebra build` binary keeps the calls only when it was built with
`--error-trace` ([`deployment.md`](deployment.md#error-traces)); without it
`e.trace` is `nil`.

```culebra
fn inner(x) {
  x.size()
}
fn outer() {
  inner(nil)
}
let e = try {
  outer()
} catch e {
  e
}
inspect(e.trace.map(fn (f) { "{f.function ?? 'top'}:{f.line}" }))
# => ['inner:2', 'outer:5', 'top:8']
```

An error a `catch` passes on keeps its trace: one no clause takes, and one
the clause throws again (`catch e { throw e }`), report the calls where it
was raised, not the `throw`. An error that crossed from an isolate
(`join()`) carries the calls made in that isolate.

A kind is also a type name, and as one it takes an error of that kind —
in a `catch` clause, a `match` arm, an annotation, and multimethod
dispatch:

```culebra
nth_ratio = fn (xs, i, d) {
  try {
    xs[i] / d
  } catch ZeroDivisionError {
    0
  } catch e: TypeError {
    "not a number, line {e.line}"
  }
}
inspect(nth_ratio([6], 0, 3))    # => 2
inspect(nth_ratio([6], 0, 0))    # => 0
inspect(nth_ratio([6], 0, nil))  # => 'not a number, line 3'
inspect(try { nth_ratio([6], 5, 3) } catch e { e.kind })  # => 'IndexError'
```

An error of a kind is an Object that carries it: the one the runtime
makes of the errors the language and its standard library raise, and one
a program throws as `{kind: 'ValueError', message: ...}`. An instance of
a class is what its class says, whatever it keeps in a field named
`kind`.

The two differ in what else they carry. A runtime error has the `line`
and `col` it was raised at — for one the standard library raises, the
call into the library — and is reported there as `Kind: message`
when nothing catches it. A thrown Object has the keys it was written
with, and is reported as `uncaught: {...}` at its `throw`.

The kinds that are type names are the ones the language and its standard
library raise: every kind in the table below, and those of the library's
namespaces (`HttpError`, `NetError`, `RegexError`, `ArgParseError`, ...).
A kind of your own is not one — `catch MyError` names a class — and is
caught by its shape, `catch {kind: 'MyError'}`.

A class declared under a kind's name shares it: `catch e: IOError` then
takes its instances and errors of that kind alike, and the name settles
nothing about the class's fields (§14). In multimethod dispatch (§20) a
parameter naming the kind outranks an `Object` one for an error of that
kind; a union or `T?` that names it ranks as a union does, below `Object`.

Code that holds the error can branch on `e.kind` as well:

    try { let x = arr[100] }
    catch e {
      if e.kind == 'IndexError' { inspect("out of range at line {e.line}") }
      else { throw e }
    }

Standard `kind` values, with the exact trigger condition and
catchability for each. Every kind populates `e.kind`, `e.message`,
`e.line`, and `e.col` identically on the VM, the JIT, and AOT
builds (unless noted).

| Kind | Trigger | Catchable |
|---|---|---|
| `TypeError` | Arithmetic / comparison on incompatible operand types; calling a non-callable; failing `: T` annotation; `to_long`/`to_float` on non-coercible value (including a String that is no number, or for `to_long` one past the Long range); `__str__` returning non-String; `*` splat of non-Array / `**` splat of non-Object; built-in arg-type check failure; mixed positional + keyword targeting the same parameter; duplicate keyword; more positionals than the `*` separator allows (`takes N positional arguments but M given`). | yes |
| `ZeroDivisionError` | Integer `/`, `%`, `**` with negative exponent collapsing to division; float `/` or `%` with RHS == 0. | yes |
| `NameError` | Read of an undefined identifier; compound assignment (`x += rhs`) on undefined `x`; REPL global lookup miss. A read that no declaration visible under the scope rules (§6) resolves, and that is not a builtin, is caught before evaluation — see Compile-time errors; a read whose declaration is visible but has not run (or was skipped) stays a runtime error. | yes¹ |
| `ImmutableError` | Assignment to a `let` (non-`mut`) binding; assignment to an immutable Object property or `Dict` entry, or to a getter's name; rebinding `self` inside a constructor body. | yes |
| `KeyError` | Dict subscript on absent key; Object subscript on absent key. | yes |
| `IndexError` | Array / String / Tensor index out of range; Tensor slice out of bounds; Tensor reduction axis out of range. | yes |
| `ValueError` | Destructure pattern mismatch (`[a, b] = ...` shape mismatch); Tensor shape / dtype mismatch; `[].min()` or other empty-collection reductions; `to_long` of a Float that is NaN, infinite, or past the Long range; JSON parse failure; walking a value nested deeper than 1000 levels (see the value-nesting bound below); a running generator or standard-library iterator stepped again from inside its own step; a native object (a `Search` index, an `Http.client`, a `Llama` model) closed, or used in a way it cannot be re-entered, from a callback of a call still running on it. | yes |
| `AttributeError` | Compound assignment (`o.x += ...`) on a missing property; reading or writing (`=`/`??=`) a member a builtin namespace doesn't have (namespaces are closed — a class or plain dict still reads/writes freely). | yes |
| `ArityError` | Call missing a required argument — too few positional args to a function or a class constructor; more positional args than a *built-in* or namespace function accepts. Surplus positionals to a **user** function are not an error: they overflow into `__ARGS__` (§19), except that a `fn name(…)` declaration dispatches, so a surplus finds no method (`DispatchError`). A class constructor ignores them, and so does a class with no `new`. A handler clause whose parameters are not the arguments its operation passes (§16). | yes |
| `DispatchError` | Multimethod call with no matching method or with ambiguous specificity tie (§20). | yes |
| `AssertionError` | Matcher failure (`assert_true` / `assert_eq` / etc.) or user `throw {kind: "AssertionError", ...}`. Message names both operands for comparison matchers. | yes |
| `SyntaxError` | Structural errors raised during AST lowering: `**rest` not last param, duplicate `*` separator, non-default param after default, `compound let`, `break` / `continue` outside loop. Surfaces at function decl evaluation, before that function runs. | yes |
| `ShadowError` | Static shadow analyzer (§6) detected a binding that shadows a captured outer name. Fires before any user `try` block can observe it. | **no** (pre-eval analyzer) |
| `IOError` | `FS` / `File` / stdlib file ops failing (missing path, permission, closed handle); `Tensor.from_csv` failure. | yes |
| `ImportError` | A member of a module read before the module declares it, in a circular `import` (A imports B which imports A), at the read (§24). | yes |
| `EffectError` | A `perform` reaches no handler, or a full-control handler clause from ordinary code (§16). Carries the perform's `e.line` / `e.col`. | yes |
| `ProcessError` | `Proc.run` spawn failure (e.g. the executable doesn't exist), or a non-zero exit / signal death under `check: true`. | yes |
| `SendError` | A value that is not Sendable was passed across an isolate boundary (`Isolate.spawn` / `tx.send`) — a native handle, a `Tensor`, a closure capturing a `mut`, a standard library function as a value, a `@packable` class, or a cyclic value. | yes |
| `ChannelError` | `tx.send` on a channel whose receivers/senders have all gone (closed). | yes |
| `ParallelError` | A `Parallel.map` / `Parallel.each` element threw; carries the failing element's index and cause (fail-fast). | yes |
| `DropContractError` | `__drop__` / `iter` / `has_next` / `next` property bound to a function that takes arguments, or a trait default named `__drop__`. | yes |
| `RecursionError` | Function-call depth exceeded the limit: 1000 frames, unless `Sys.set_recursion_limit` (stdlib §Sys) changed it. Every user-function entry counts one frame (fn, lambda, method, constructor — field initializers run inside the constructor's frame); built-in helpers and multimethod dispatch do not. The limit and the reported depth are identical on every backend, and reported at the call site. Past 1000 frames a call also needs room on the native stack, and where that runs out first the error says so (`the stack is full at depth N`). The count unwinds with `throw`, so a `catch` regains the full budget. | yes |
| `RuntimeError` | Fallback when the engine catches an unconverted `std::runtime_error` from a not-yet-migrated throw site. `e.line == 0` and `e.col == 0` are possible in this case only. | yes |

A source that does not parse is refused before any of it runs, with the
position the parser could not get past and what would have let it go on
from there:

    SyntaxError: unexpected '2', expecting ',', ')' or an operator.
      at prog.cul:1:7
          1 | add(1 2)
            |       ^

A token that was due at that point is listed by its text: a closing
bracket, a keyword, a separator. The operators that may follow any
complete expression are named together as `an operator`, and whatever may
start an expression as `an expression`. Whitespace and comments are never
listed.

Uncaught errors print as `Kind: message`, followed by the calls that led
there (`e.trace`) with the line of code the error was raised on under the
first of them, and exit with status 1 (an uncaught Ctrl+C prints
`interrupted` and exits with 130):

    TypeError: 'size' is not a method of Nil
      at lib.cul:2:3 in inner
          2 |   x.size()
            |   ^
      at lib.cul:5:3 in outer
      at main.cul:2:1

A `culebra build` binary has no source to show a line of, and lists the
calls only when built with `--error-trace`; without it the position alone
follows the message (`  at 2:3`).

The same line more than three times in a row prints three times and then
as `[previous line repeated N more times]`, so a `RecursionError` takes a
few lines rather than a thousand. A value the program throws prints the
calls that led to its `throw` the same way. User-thrown
values via `throw expr` print as
`uncaught: {value}`, the position being the `throw`'s own —
unless the value is the error a `catch` received for a runtime error,
which reports as that error at the position it was raised, even when it
crossed an isolate boundary first.
A value re-raised across an isolate boundary carries no position — the
`throw` that produced it ran on another thread — and prints without one.

An exception that is not culebra's (a C++ exception of its own type that
a native function or an embedding host's function lets out, or an
Objective-C `NSException` from a system framework) is not one a `catch`
takes. It ends the program the same way on every engine, whether it
reaches the top of the program, of an isolate or of a `Parallel` worker:
the `defer`s of the scopes it leaves run, innermost first, as for an
uncaught `throw`; then one line on stderr names it, by its type and, for
an `NSException`, its name and reason; then the process aborts
(`SIGABRT`, exit status 134 from a POSIX shell; on Windows the C runtime's
fast fail, exit code `0xC0000409` as from any C or C++ `abort()`, which an
MSYS2 shell shows as 127). A C++ standard exception
(a `std::exception`) is the one kind not treated so: it is reported as an
error with its message, which ends the program with status 1 at its top,
and is a `RuntimeError` at the join of an isolate or a `Parallel` worker.

    uncaught foreign exception: NSException: NSRangeException: index 5 beyond bounds

¹ The `NameError` for a read that no declaration visible under the scope
rules resolves (and that is not a builtin) is the exception: it is
caught before evaluation (see Compile-time errors) and so is *not*
catchable. Every other `NameError` — a declaration that is visible but
has not run, a skipped conditional declaration, `x += rhs` on an
undefined `x`, a REPL line — is a runtime error and is catchable.

### The value-nesting bound

A loop can build a value of unbounded depth (`a = [a]` repeated). Every
operation that walks a value's nesting — printing (`inspect` / `print` /
interpolation / `to_string` / `join`), `==` / `!=`, `hash`, membership
(`contains` / `index_of`), sending across an isolate boundary
(`Isolate.spawn` arguments, `tx.send`, `Shared.new` — where a chain of
closures nesting through captures counts the same way), and the
`@derive`d methods — stops at 1000 levels and raises a catchable
`ValueError` (`nesting too deep (limit 1000)`) at the call site,
identically on every backend. A same-pointer comparison (`a == a`)
answers without walking. Building, indexing, and dropping a deeper value
stay safe at any depth — teardown is bounded internally, not by this
error. `JSON` / `TOML` / `XML` apply the same limit to their own trees
(see the stdlib reference).

A `Tensor`'s autograd graph is not value nesting and is not subject to
this bound: `.backward()` and dropping an unevaluated graph both stay
safe at any depth, with no `ValueError` cap. A computation graph has no
natural "too deep" — an RNN unrolled over a long sequence is a
legitimate graph, not malformed data — so both are internally bounded
without an artificial depth limit (see the Autograd section of the
stdlib reference).

### Compile-time errors

Three checks run when the program is loaded, before any `try` block runs —
so user code cannot catch them. All abort with the same `Kind: message`
format and run identically on every backend.

* **`ShadowError`** — a binding that shadows a captured outer name; see
  "Shadow prohibition" in §6 for the rule.
* **`NameError` (statically undefined)** — a read of a name for which no
  declaration is visible at that point under the scope rules of §6, and
  that is not a builtin. The message is `NameError: undefined variable
  'x'`. It is reported before anything runs, whether or not
  the code would be reached. This includes a name bound nowhere; a read
  after the scope that declared the name has closed (after a `{ ... }`
  block, after a loop body including the `for` variable, after a `match`
  arm, after an `if` / `cond` / `?:` arm, after a `catch`); a read that
  comes before the declaration in the same function (use-before-def,
  `inspect(a)` followed by `let a = 1`);
  and a decorator's callee that nothing declares. A loop body is a fresh
  scope per iteration, so a declaration below a read never runs first.
* **`ImmutableError` (reassignment)** — a bare `x = v` after a `let x` of
  the same variable, with no `mut` declaration of it in between, is
  reported as `ImmutableError: cannot reassign 'x' (declared without
  'mut')`.

The remaining cases stay at *runtime*, catchable by `try`/`catch`, because
a declaration is visible but may not have run, or the failure cannot be
proven statically:

* a function body reading a variable of an enclosing function whose
  declaration has not run when the function is called (`let g = fn () { x }`,
  then `g()`, then `let x = 1`);
* a declaration in a conditionally evaluated position that was skipped
  (`c && (let q = 5)` then `q`, or a later test of an `if`,
  `if a { … } else if (let m = f()) > 0 { … }` then `m`, when `a` was
  true);
* compound assignment (`x += rhs`) on an undefined `x`;
* a REPL line, which is resolved against the session when it runs;
* every other `ImmutableError` (a bare-declared name, a parameter, a field
  of an immutable binding, a write reached before the `let`, such as inside
  a closure written above it), and missing / unknown kwargs.

### Assertion API

There is no `assert` keyword or builtin. For tests, use the matcher
family (`assert_true` / `assert_eq` / etc., see §19 and `docs/stdlib.md`).
For production invariants, throw an Object:

```culebra
# doctest: skip
if !cond {
  throw {kind: "AssertionError", message: "..."}
}
```

Assertion control flow is written out rather than hidden behind a
keyword that a build flag can switch off.

### JIT support

The JIT lane supports `throw` / `try` / `catch` / `defer` with
semantics identical to the VM's:

* `throw` / `try` / `catch` propagate across function boundaries via
  LLVM `invoke` / `landingpad` and the Itanium C++ personality.
* `defer` registers a closure on a defer stack; a scope cleanup
  landingpad runs it on fall-through, `return`, and throw-unwind
  paths. This holds at every level — inside a lexical-scope block
  (`{ defer { ... } ... }`), directly in a function body, and at the
  top level — so cleanup fires even when an uncaught throw, or an
  exception that is not culebra's (see "Runtime errors" above),
  escapes the function or the program.

Internal runtime errors (`TypeError`, `ZeroDivisionError`, etc.) flow
through user `try/catch` as structured Error Objects on both backends
— see "Runtime errors" above.

---

## 16. Algebraic effects

An **effect** is an operation whose meaning is supplied by the dynamically
enclosing context rather than fixed at the call site. Code `perform`s an
operation; a `handle` block installed higher on the call stack decides what
the operation does — and whether, and how many times, to **resume** the code
that performed it. One mechanism expresses generators, exceptions, cooperative
scheduling, and backtracking search without each needing dedicated syntax.

Effects lower, at parse time, to ordinary Culebra classes plus a small runtime,
so all three backends run identical code and behave identically.

### Declaring an effect

`effect fn` introduces either an **operation** (no body) or an **effectful
function** (with a body):

    effect fn log(msg)              # operation: performed, handled elsewhere
    effect fn greet(name) {         # effectful fn: may perform operations
      perform log("hi {name}")
      name
    }

An operation declaration only names the operation and its parameters; invoking
it directly is an error — it must be reached through `perform`. An effectful
function binds its arguments and checks a `-> T` annotation as a plain fn
does, whether ordinary code calls it or another effect body does.

An effectful function's body is lowered into a synthesized computation class,
so a bare `self` there could only name that internal object, and it may not be
referenced (`self is not available inside an effect fn body`) — pass what you
mean as a parameter, or bind it outside as `let me = self`. A `handle { ... }`
body is not restricted: it stays where it was written, so inside a method
`self` is still that method's receiver. Both promote their locals onto the
synthesized object, where a local keeps plain-variable semantics: one holding
a function is a value, not a method of that object, so `f == f` stays true,
calling it (`f()`) passes no receiver exactly as it would in a plain fn, and
passing it on leaves the receiver to whatever call follows (`holder.f = f`,
then `holder.f()` sees `holder`).

`fn` is the function the code was written in, as anywhere else. In a
`handle` body and its `with` clauses (the `return` clause too) it is the
function around the `handle` (in a method, the bound method). In an
effectful function's body and its parameters' defaults it is that effect
fn, so `fn(…)` there is a call to it exactly as a call by its name is, and
the operations it performs reach the same handlers. At the top level,
reading `fn` is a `NameError` where it is read, as it is outside a
`handle`.

```culebra
effect fn tick()
effect fn countdown(n) {
  if n == 0 {
    return fn.name
  }
  perform tick()
  fn(n - 1)
}
mut ticks = 0
inspect(handle { countdown(3) } with tick(k) {
  ticks += 1
  k(nil)
})               # => 'countdown'
inspect(ticks)   # => 3
```

### Performing an operation

`perform op(args)` suspends the current computation and transfers to the
nearest enclosing handler for `op`:

```culebra
effect fn ask()
let x = handle {
  let n = perform ask()
  n + 1
} with ask(resume) {
  resume(10)
}
inspect(x)  # => 11
```

The operation's declaration binds what `perform` passes, as a plain fn's
parameter list binds a call: defaults fill in, `*rest` and `**kw` collect, and
keyword and `**` arguments go where a call's would. A `perform` the
declaration does not take is refused at the `perform`, as a call of a plain
`fn op(…)` is. A `-> T` on the declaration checks the value the handler
resumes with, also at the `perform`.

```culebra
effect fn fetch(key, *, fallback = 0)
inspect(handle {
  perform fetch('a')
} with fetch(key, fallback, resume) {
  resume([key, fallback])
})  # => ['a', 0]
```

A `perform` that sees no declaration of its operation (none was written, or it
is declared in another module) passes its arguments as written, so they can
only be positional.

### Handling

`handle { BODY } with op(params…, resume) { CLAUSE }` runs `BODY` with a
handler installed for the duration. When `BODY` (or anything it calls)
performs `op`, the matching clause runs with the operation's arguments bound to
the leading parameters and the **continuation** bound to the last parameter
(`resume` above) — a first-class function that resumes the performing code with
the value passed to it. `resume()` with no argument resumes with `nil`.

A clause takes one parameter for each argument its operation passes (one per
name the declaration binds), and then the continuation. A clause that takes
another count is a `SyntaxError` where the `handle` sees the operation's
declaration, and otherwise an `ArityError` when a `perform` reaches it.

A parameter may say `mut`, have a type, or be a pattern, as in
`with tick((a, b), mut n: Long, resume)`, and so may a `return` clause's. A
value of another type is a `TypeError`, raised in the clause.

A handler may resume, or not — declining to call `resume` discards the rest of
the performing computation:

```culebra
effect fn fail()
let r = handle {
  perform fail()
  "unreachable"
} with fail(resume) {
  "aborted"
}
inspect(r)  # => 'aborted'
```

#### Multiple operations, and a `return` clause

One `handle` may carry several `with` clauses (one per operation) and an
optional `with return(v) { … }` that maps `BODY`'s normal-completion value:

```culebra
effect fn get()
effect fn put(v)
mut cell = 0
let out = handle {
  let a = perform get()
  perform put(a + 5)
  perform get()
} with get(k) { k(cell) }
  with put(v, k) { cell = v; k(nil) }
  with return(v) { "final={v}" }
inspect(out)  # => 'final=5'
```

The `return` clause applies only to *normal* completion. When a handler aborts
(never resumes), its own value is the result and `return` does not run.

### Resuming more than once (multi-shot)

A continuation is multi-shot: a handler may call `resume` any number of times,
and each call independently re-runs the rest of the performing computation from
its suspension point. This expresses nondeterminism / backtracking:

```culebra
effect fn choose(a, b)
let all = handle {
  let x = perform choose(1, 2)
  let y = perform choose(10, 20)
  x + y
} with choose(a, b, k) {
  [k(a), k(b)]
}
inspect(all)  # => [[11, 21], [12, 22]]
```

Each fork has its own copy of the computation's variables (the handled
block's, and those of each effect fn it suspended inside), and a closure the
computation holds, made before the fork, reads and writes that fork's copy.
Variables declared outside the computation, such as module variables, are
shared by every fork, and so are the values the variables refer to: an array
or object, and a closure held in one, is the same in every fork.

A `for` whose body performs goes on in each fork from the element it was at:

```culebra
effect fn pick()
effect fn row() {
  mut s = ""
  for x in ["a", "b"] {
    let n = perform pick()
    s += "{x}{n} "
  }
  s
}
inspect(handle { row() } with pick(k) { [k(1), k(2)] })
# => [['a1 b1 ', 'a1 b2 '], ['a2 b1 ', 'a2 b2 ']]
```

An iterator that cannot be copied is one iterator in every fork, and each fork
takes the elements the others have left. These are a generator, an iterator
with a `next` of its own, one that something else also holds (a variable,
say), one that reads a file, a connection, a channel or a `SharedBuffer`, the
lazy `graphemes`, `words`, `sentences`, `windows`, `distinct`, `flat_map` and
`flatten`, and a chain over any of these. Walk `it.collect()` instead for each
fork to have them all.

### Dynamic scope and effectful calls

Handlers are **dynamically** scoped: a `perform` reaches the nearest handler on
the current call stack, not the lexically nearest. Calling an effectful
`effect fn` from a handled body delegates into it, so its `perform`s reach the
same handlers:

```culebra
effect fn ask2()
effect fn double() {
  let n = perform ask2()
  n * 2
}
inspect(handle { double() } with ask2(k) { k(21) })  # => 42
```

### Plain functions and effects

Ordinary (non-`effect`) functions participate fully. A `perform` in a plain
fn dispatches straight off the dynamic handler stack, and a plain fn may call
an effect fn (and vice versa) — including through first-class uses like
`.map(f)`:

```culebra
effect fn ask()
fn greet() {
  # a plain fn performing an effect
  let name = perform ask()
  "hi " + name
}
inspect(handle { greet() } with ask(k) { k("ana") })  # => 'hi ana'
```

What makes this work is a classification of each handler clause at parse
time:

* **tail-resumptive** — `resume(v)` called exactly once, as the clause's
  final statement. The clause runs like a plain function call at the perform
  point; the native call stack is the continuation. This is the common case
  (dependency injection, state, mocking, logging). No continuation is
  captured, so a long chain of tail performs uses constant stack, and a
  `defer` in the clause fires when the clause returns — before the performing
  code proceeds — under both plain-fn and `effect fn` dispatch.
* **abort** — the clause never calls `resume`. Its result becomes the
  `handle`'s result: the stack between the perform point and the `handle`
  unwinds, running `defer`s on the way, and the unwind is **not** observable
  by `try/catch` in between (it is not an exception).
* **full-control** — anything else (multi-shot, a non-tail `resume`, storing
  or passing `resume`). The continuation must be captured, which only an
  `effect fn` body can support: reaching a full-control handler from a plain
  fn raises `EffectError`. This is the one remaining case where the
  `effect fn` marker is required.

The classification is deliberately conservative: any use of `resume` other
than a lone tail call classifies the clause as full-control (which is always
safe — it only means direct dispatch from plain code refuses it).

### Capturing an enclosing binding

A nested `handle` — written inside an effectful `effect fn` body or another
`handle` body — may read and write the enclosing computation's locals:

```culebra
effect fn outer()
effect fn inner()
effect fn work() {
  let base = perform outer()
  handle {
    base + perform inner()
  } with inner(k) { k(100) }
}
inspect(handle { work() } with outer(k) { k(5) })  # => 105
```

Effects compose with generators in both directions — a `handle` expression
inside a generator body, and a named generator fn inside an effect body:

```culebra
effect fn scale()
fn doubled() {
  yield handle { perform scale() * 2 } with scale(k) { k(10) }
  yield 7
}
inspect(doubled().collect())  # => [20, 7]
```

### Semantics and limitations

* Performing an operation with **no handler** raises `EffectError`.
* Reaching a **full-control** handler clause (multi-shot / non-tail `resume`)
  from a `perform` or effect-fn call in ordinary code raises `EffectError`:
  the native frames in between cannot be captured as a continuation. Route
  such performs through an `effect fn` run under the `handle`.
* Inside an **effect fn or `handle` body**, a `perform` is supported only in
  **statement position** or an unconditionally-evaluated operand. A `perform`
  in a short-circuit (`&&` / `||` / `??` / `??=`) operand, past the second
  operand of a chained comparison (`a < b < c`), in a ternary arm, a
  method-chain receiver, or a control-flow condition is rejected at parse
  time (symmetrically on every backend). In a **plain fn**, a `perform` is an
  ordinary expression with no positional restrictions.
* Errors inside an effect body report the line and column where the failing
  code was written, as in a plain fn. An unhandled `perform`'s
  `EffectError` carries the perform's position as `e.line` and `e.col`.
* Effects and generators **compose**: a named generator fn declared in an
  `effect fn` / `handle` body works (and may read the body's locals), a
  self-contained `handle { … }` expression works inside a generator body
  (including in a yielded expression or a loop), and a bare `perform` in a
  generator body dispatches dynamically — against the handlers installed at
  the `.next()` call that runs it. An `effect fn` may be declared inside a
  generator body too. The remaining boundary, rejected at parse time
  (symmetrically): a **bare `yield`** in an effect body (the body itself is
  not a generator — wrap the yield in a nested generator fn).
* A `defer` at an effect fn or `handle` body's statement level runs when the
  body is left by **any** path: normal completion, a `throw` unwinding through
  it, or an abort — whether a handler clause returns without resuming or an
  abort *signal* unwinds the driver from a plain-fn `perform` or a
  cross-handle abort. A tail or abort clause that exits by `throw` without
  resuming also runs the suspended body's defers; only a **full-control**
  clause's throw leaves them pending — it may have kept `resume`, and a kept
  continuation runs its defers when a resumed fork completes. A `defer`
  nested in control flow, or a `perform` inside a `defer`, is rejected at
  parse time.
* A `return` in a **handler clause** ends the clause, and its value is the
  `handle`'s (an abort). A `return` in a **`handle` body**, or a `break` /
  `continue` to a loop around it, is rejected at parse time: it would end
  only the `handle`, not the function or loop around it, so give the value as
  the body's last expression instead. In an `effect fn` body, `return`
  returns from the effect fn, as in any fn.
* In an effect fn or `handle` body, a `return`, `break` or `continue` may
  leave an `if` or a loop. One that would leave a `try`, a `match` or an
  expression is rejected at parse time: take the value out of it first, and
  leave after it. So is one that would leave a `for` that destructures
  (`for k, v in …`), which takes no `perform` inside either: iterate a single
  value there.
* The variables of an effect body are released where a plain fn's are, as
  their scope is left and the last declared first (§17). An error or an abort
  that leaves several effect fns at once runs the defers of them all first,
  and releases their variables then. A full-control clause
  holds the suspended body's variables as they were when it suspended, for
  another `resume`, so what they hold is released only after the clause ends. A
  `for` left early releases the generator it walks and does not close it, since
  another resumption may be walking the same one.
* A **named fn** declared in an effect body must sit at the body's statement
  level (one buried in nested control flow is rejected at parse time); it may
  be a generator and may reference the body's locals.
* Handlers are **isolate-local**. A `handle` installed on one thread is not
  visible to a spawned isolate; a `perform` inside the child reaches only
  handlers installed within that same isolate (an unhandled operation there
  raises `EffectError`, which propagates to the parent on `join`). This
  follows the concurrency invariant that a script value — and a continuation
  is one — never crosses an isolate boundary.

---

## 17. Memory model

### Reference counting

All heap-allocated types (`Array`, `Object`, `Function`, and in the
JIT internal `Cell`s and `Closure`s) are reference-counted.

* An object's refcount starts at 1 when created.
* Binding to a new variable, pushing into an array, or storing into
  an object property increments the refcount.
* Overwriting a variable, property, or array slot decrements the
  overwritten value's refcount.
* When the refcount hits zero, the object is freed and each of its
  held references is decremented.

### Cycle collection

Pure reference counting cannot reclaim cycles (`a.c = a`). Both
backends register every refcounted heap object with an auxiliary
cycle collector that runs a mark-and-sweep periodically (an adaptive
threshold — see §25 for the exact schedule, which differs between
backends) and at program exit.

* Subject to collection: `Array`, `Object`, `Tuple`, `Set`, and the
  environments captured by closures (plus `Closure` / `Cell` in the
  JIT). Both backends reclaim every container cycle shape, including
  one routed purely through `Object` property maps.
* `String` is not refcounted. String bytes come from a per-`Runtime`
  slab, and `String` is a **traced-only** value: it carries no
  refcount to hit
  zero, so the tracing sweep above is its sole reclaimer rather than
  a cycle-only backstop.

Cyclic data is retrieved and mutated normally; once no external root
keeps the cycle alive, the collector frees it on the next cycle.

### Display of cycles

Printing a cycle produces `{...}` / `[...]` at the re-entry point
rather than infinite recursion (see §8).

### Auto-drop (RAII)

If an `Object` has a `Function`-typed property named `__drop__` that takes
no arguments, the runtime calls it automatically when the object's
properties map is about to be released. `__drop__` is the object's
**release hook**. The contract is enforced at assignment: binding
`__drop__` to a function that takes arguments raises a
`DropContractError`.

The name `drop` itself is an ordinary one. A method or a property
called `drop` takes what parameters it likes, is never run for the
object, and runs every time it is called (see "Releasing early" below
for the one thing `x.drop()` does on its own).

```culebra
# doctest: skip
File.open = fn (path) {
  h = _native_open(path)
  {
    read: fn () {
      _native_read(h)
    },
    __drop__: fn () {
      _native_close(h)
    },  # called on scope exit
  }
}

{
  let f = File.open('data.txt')
  process(f.read())
}
# f's drop ran here
```

**Cascade**: when a parent's `__drop__` returns, its properties map is
cleared, which decrements each child's reference count. Children
whose count reaches zero have their own `__drop__` invoked, and so on.
Parent-before-child order is guaranteed, and siblings under a single
parent release in property-declaration order (Array/Tuple/Set
elements in element order) — the same on every backend and platform.

**Exceptions**: an exception thrown from `__drop__` is logged to stderr
(`__drop__: ` and the error) and swallowed so that the rest of the
cleanup cascade proceeds.

**Releasing early**: `x.__drop__()` runs the hook now, and the release
that would have come later does not run it again: the hook runs at most
once, whatever calls it. `x.drop()` does the same for a receiver that
has a hook and no `drop` of its own, which is how the standard
library's handles are closed (`file.drop()`, `tx.drop()`). Both answer
`nil`. A receiver that does have a `drop` (a method, a property, a
trait default) gets that member called, like any other, and releases
early with `x.__drop__()`. One with neither a hook nor a `drop` has no
such method: the call is the `TypeError` any missing method gives.
The guard is on these calls without arguments: `x.__drop__(1)` is an
ordinary call, which discards the extra argument as any call does and
runs the hook each time, as calling the value `x.__drop__` does (below).

```culebra
class Conn {
  new(id) {
    @id = id
  }
  __drop__() {
    inspect("closed {@id}")
  }
}
class Basket {
  new() {
    @n = 2
  }
  drop() {  # an ordinary method: "drop one item"
    @n -= 1
    @n
  }
  __drop__() {
    inspect('basket gone')
  }
}
{
  let c = Conn(1)
  c.drop()           # => 'closed 1'
  c.drop()           # already released: nothing runs
  let b = Basket()
  inspect(b.drop())  # => 1
  inspect(b.drop())  # => 0
}                    # => 'basket gone'
```

Read as a value, `x.__drop__` is the hook's function, and calling that
value is an ordinary call, with no once-only guard. `x.drop` is `nil`
unless the object has a `drop` of its own.

**Failed construction**: a class instance exists from the moment
`C.new(...)` is entered — before its arguments bind and before its
field initializers run — so a constructor call that throws anywhere
(a missing or wrong-typed argument, a throwing default, a field
initializer, the body) still drops the half-built instance. A
dispatch miss on an overloaded `new` throws before any instance is
built, so nothing is dropped there.

**Reentrant drop bodies**: a `__drop__` body may mutate the object's own
fields, including releasing a reference that is itself part of a
cycle with the object being dropped (`self.other = nil`). This is
safe — it cannot cause `__drop__` to fire a second time or corrupt the
cascade; `__drop__` runs exactly once no matter what its own body
releases.

What the body does to the references to its own object stands once it
returns or throws. A reference it lets go of is gone: an object whose
`__drop__` breaks its own cycle is reclaimed as soon as nothing else holds
it, without waiting for a collection. A reference it stores (`log.push(self)`)
is a reference like any other, whatever fired the `__drop__`: an explicit
`x.drop()`, a scope's exit, the last reference going away, or a
collection that found the object unreachable. The object stays for
whoever holds it, whole, dropped and never dropped again. The same goes
for anything the body takes out of the object, such as a field's value.

**Replacement order**: overwriting what a slot holds — `a[i] = v`,
`o.x = v`, `o[k] = v`, or reassigning a variable — stores the new
value first and releases the old one after. A `__drop__` that the release
runs therefore finds the new value in that slot, never the value being
dropped, and it may grow or rewrite the container freely: if it assigns
to the same slot, its own write is the one that stays.

```culebra
mut box = [nil]
box[0] = {__drop__: fn () {
  inspect(box[0])
}}
box[0] = 'next'  # => 'next'
```

**Cycles**: a reference cycle does not block `__drop__`. A cycle whose
members are owned by a scope — created under it and unreachable from
outside when it exits — is dropped **at that scope's exit**, newest
member first, on both backends:

```culebra
let log = []
make_thing = fn (id) {
  {id: id, __drop__: fn () {
    log.push(id)
  }}
}
{
  let a = make_thing('a')
  let b = make_thing('b')
  a.other = b
  b.other = a
}             # both drop at the block's exit, despite the cycle
inspect(log)  # => ['b', 'a']
```

The owning scope is wherever the cycle last escaped to: a cycle that
rides out of a function as its return value drops at the *caller's*
scope exit once discarded. A resource captured by a sibling
**closure**, or cycled through its own closure slot, also drops at the
owning scope's exit. Two shapes miss the
deterministic window on every lane: a closure-only cycle that holds
the resource without the resource referencing it back (e.g. a
recursive local `fn` capturing it), and cyclic garbage discarded
directly at the **top level** (a scope that never exits). Those fire
at the **GC backstop**:
a collection finalizes every orphaned resource exactly once — before
reclaiming memory, while the structure is still intact — in the
spirit of Python's PEP 442. The background collections run on an
allocation threshold and find their roots conservatively, so *when*
one of them reaches a given orphan is not specified; `GC.stat()` runs
a collection that finds its roots from the reference counts, and it
finalizes every orphan unreachable at that call, on every backend.
Finalization order within one collection is unspecified. The
collection at **program exit** is the
exception: like top-level bindings (below), an orphan that survives to
exit is *not* finalized — its memory is reclaimed but `__drop__` does not
run, on every backend. When cleanup must happen at a known point,
break the cycle manually before the last reference is released (e.g.
`a.other = nil`), use an explicit `.drop()`, or `defer` (§15) at the
scope that owns the resource.

**Very large cycles**: the scope-exit cascade above has a size limit
tuned to keep ordinary programs synchronous; a scope that drops an
unusually large number of cycle-bearing objects at once (thousands,
not the handful in typical code) may not resolve all of them at that
scope's exit — the excess defers to the GC backstop instead, with the
same unspecified-order, PEP-442-style finalization described above.
Nothing is lost, only delayed; ordinary programs never approach this
size.

**Binding-scope caveat**: `__drop__` fires reliably when the object is
held in a **block-scoped** binding whose `__drop__` function was produced
by a **factory function** (so the closure captures the factory's
call env, not the surrounding scope). The idiom mirrors tutorial §5
closures-as-objects and works out of the box:

```culebra
make_thing = fn () {
  {__drop__: fn () {
    inspect('cleaned')
  }}  # captures make_thing's env
}
{
  let t = make_thing()  # block-scoped binding
}  # drop fires here
```

Binding a `__drop__`-bearing object at the **top level** leaves it alive
until program exit *without* running `__drop__`, on every backend: every
backend suppresses `__drop__` where the top-level scope is released, and
an **uncaught** error is the same exit — the scopes the error passes
through release deterministically (each one's `defer`s, then its own
bindings, innermost first), but the top level's own bindings still
leak un-dropped. The same holds for an object something else keeps
until exit, such as one a trait's default method captured: no `__drop__`
runs once the program is over. For script-wide resources, prefer
`defer` (§15) or explicit cleanup, which run on both exits.

**JIT**: auto-drop fires under `--jit` with the same timing as the
VM — at scope exit, cycle members included, closure-held shapes too
(backstop-only shapes as above);
top-level orphans go to the GC backstop on both, and top-level
*bindings* still leak un-dropped at program exit. The well-known property contract
(a `Function` bound to `__drop__`/`iter`/`has_next`/`next` takes no arguments) is enforced at
assignment time on both backends, on every write surface: literal
properties, computed subscript keys (`o[k] = v`), native builders
(`JSON.parse` etc.), values rebuilt on the receiving side of a channel
transfer, class declarations (a class whose method template binds a
well-known name to a non-conforming function — wrong arity, or an
overload set — raises `DropContractError` when the declaration runs),
and trait default implementations, which reach every conforming
instance and are checked where the `trait` is declared (and a default
under `__drop__` is refused there whatever it takes: no default is ever
a release hook). A body-less
trait method only states a requirement, so it binds nothing and is not
checked.
The error says what the runtime does with the name, and points at what
breaks the contract: the method's name in a class or a trait, the key in
an object literal, the assignment for `o.name = f`. `culebra lint`
reports the class, trait and object-literal cases ahead of the run, as a
warning.
When the target slot is immutable, `ImmutableError` wins over the
contract check, and a failed check leaves the old value in place.
`static` members are a namespace, not part of the instance protocol:
a static named `__drop__` (any arity) is an ordinary function — it is not
contract-checked and is never auto-invoked, and `C.__drop__()` calls it
like any other static. The at-most-once guard of an explicit release
belongs to instances: on a class object, an enum or a namespace,
`__drop__` and `drop` are member names like any other, and one that is
not there is the error any missing member gives.

```culebra
class Pool {
  static __drop__() { 'pool emptied' }
  __drop__() { inspect('connection closed') }
}
inspect(Pool.__drop__())  # => 'pool emptied'
let c = Pool()
c.drop()                  # => 'connection closed'
c.drop()                  # already dropped: nothing runs
```

The contract is about functions. A value that is not a `Function` is data
that happens to use the name, and binds like any other property — text a
program does not control decides its own keys:

```culebra
let page = JSON.parse('{"items": [1, 2], "next": "/page/2", "drop": false}')
inspect(page.next)    # => '/page/2'
inspect(page.keys())  # => ['items', 'next', 'drop']
```

Such an `Object` is not a protocol member of anything: nothing runs when
it goes away, and a `for` walks it by its keys like any other `Object`.

---

## 18. Built-in type methods

The methods below are part of the language: they are available on any
value of the corresponding type without any `import`, and cannot be
shadowed by user code (for `String`, which has no property store; for
`Array`/`Object`, a user-defined property of the same name wins and
the built-in is a fallback).

Global built-in functions (`inspect`, `to_string`, `Math.*`, `IO.*`,
matcher family `assert_true` / `assert_eq` / etc.) are specified
separately in [`docs/stdlib.md`](stdlib.md).

**Well-known method names (protocols).** Several method names are
recognized by the runtime and let plain `Object`s opt into language
features. They are checked by name on both backends:

| Method | Purpose | Defined in |
|---|---|---|
| `__add__`, `__sub__`, `__mul__`, `__div__`, `__mod__`, `__pow__`, `__matmul__`, `__neg__`, `__eq__`, `__lt__`, `__le__`, and the reflected `__radd__`, `__rsub__`, `__rmul__`, `__rdiv__`, `__rmod__`, `__rpow__`, `__rmatmul__` | Operator overloading | §10 |
| `__str__` | Custom display form | §10 |
| `__drop__` | RAII cleanup hook | §17 |
| `iter`, `next` | Iterator protocol | §18.5 |

Conventions:

* Types follow §14. `Any` denotes any value.
* Positional indices are zero-based. Negative indices where noted
  count from the end (`-1` is the last element).
* Length and indexing for `String` are in **bytes** (the Go model).
  Unicode-aware traversal is explicit: `iter()` / `code_points()` walk
  scalars and `graphemes()` walks extended grapheme clusters.

### 18.1 String methods

All string methods accept `String` or `StringView` as receiver (and
where shown, as argument — `StringLike`). They return new values; the
receiver is never mutated.

| Signature                                       | Description                          |
|-------------------------------------------------|--------------------------------------|
| `s.size() -> Long`                              | Byte length.                         |
| `s.empty() -> Bool`                              | Whether `size() == 0`.               |
| `s.presence() -> String \| StringView \| Nil`   | `s` unchanged if non-empty, else `nil` — pairs with `??`/`?.` for "use it if there's anything there" (`x.presence() ?? default`). |
| `s.upper() -> String`                           | Uppercase, full Unicode case mapping (UAX #21). A mapping may change the length: `'ß'.upper()` is `'SS'`. |
| `s.lower() -> String`                           | Lowercase, same mapping rules.       |
| `s.capitalize() -> String`                      | First letter titlecase, the rest lowercase (Python/Ruby `capitalize`). |
| `s.title() -> String`                           | Every word's first letter titlecase, the rest lowercase. Word boundaries are UAX #29, so `"o'neil".title()` is `"O'neil"` — the apostrophe does not start a word. |
| `s.normalize(form: StringLike = "NFC") -> String` | Unicode normalization: `"NFC"`, `"NFD"`, `"NFKC"`, or `"NFKD"`. Composed and decomposed spellings of the same text compare equal after `normalize()`; equality itself is by bytes (§8), so it does not normalize for you. Any other `form` is a `ValueError`. |
| `s.eq_ignore_case(other: StringLike) -> Bool`   | Default caseless matching (full case folding), so `'Straße'.eq_ignore_case('STRASSE')` is `true`. Canonical equivalence is deliberately not folded in — `normalize()` both sides for that. |
| `s.reverse() -> String`                         | Reversed by Extended Grapheme Cluster (UAX #29), so an emoji ZWJ sequence or a base+combining pair survives intact. A new String — unlike `Array.reverse()`, which mutates in place and returns `nil`. |
| `s.repeat(n: Long) -> String`                   | `n` copies concatenated. `n == 0` → `""`; a negative `n` is a `ValueError`, as is a result too large to allocate. |
| `s.truncate(max: Long, ellipsis: StringLike = "...") -> String` | `s` unchanged if it already fits in `max` bytes; otherwise cut so the result (content + `ellipsis`) is exactly `max` bytes. Byte-based like `slice`, so a multi-byte scalar can split at the cut point. `max < 0`, or too small to fit `ellipsis`, is a `ValueError`. |
| `s.trim() -> String`                            | Remove leading/trailing Unicode whitespace (the `White_Space` property, so NBSP and U+3000 count, not just ` `/`\t`/`\n`/`\r`). |
| `s.trim_start(chars: StringLike = "") -> String` | Trim from the start. No arg → whitespace; `chars` → leading scalars in that set (no ranges). |
| `s.trim_end(chars: StringLike = "") -> String`  | Trim from the end. e.g. `s.trim_end("\n")`. |
| `s.tr(from: StringLike, to: StringLike) -> String` | Per-scalar translation, character-list form — no `a-z` ranges or `^`. Each scalar of `s` found in `from` becomes the scalar at the same position in `to`; a shorter `to` repeats its last scalar, an empty `to` deletes. `s.tr("０１２３４５６７８９", "0123456789")`. |
| `s.split(sep: StringLike, limit: Long = 0) -> Array<StringView>` | Split on every occurrence of `sep`. Empty `sep` → `[s]`. Elements share a single source. `limit` caps how many pieces come back, the last one holding the remainder (`'a.b.c'.split('.', 2)` → `['a', 'b.c']`); `0` is uncapped and a negative one is a `ValueError`. |
| `s.rsplit(sep: StringLike, limit: Long = 0) -> Array<StringView>` | The same pieces, but `limit` is filled from the right: `'a.b.c'.rsplit('.', 2)` → `['a.b', 'c']`. The result stays in left-to-right order, and without a `limit` the two agree. |
| `s.split_whitespace() -> Array<StringView>`     | Split on runs of Unicode whitespace, with no empty piece at either end: `'  a  b '.split_whitespace()` is `['a', 'b']`, where `split(' ')` keeps the empties. |
| `s.split_once(sep: StringLike) -> Tuple \| Nil` | The two halves around the *first* `sep`, or `nil` when it does not occur — the shape a `key=value` parse wants, where `split` would break on a value containing `sep`. An empty `sep` never splits, so `nil`. |
| `s.rsplit_once(sep: StringLike) -> Tuple \| Nil` | The halves around the *last* `sep`, or `nil`. |
| `s.split_iter(sep: StringLike) -> Iterator<StringView>` | Lazy variant of `split`. Short-circuits with `.take(n)` over huge inputs. |
| `s.lines() -> Array<StringView>`                | Split on `\n`, `\r\n`, or `\r`. The terminator is dropped and a trailing one yields no final empty element, so `"a\nb\n".lines()` is `["a", "b"]` — the same line boundaries as `File.lines()`. Eager like `split`. |
| `s.replace(pat: String \| Regex, repl: String \| Function) -> String` | Replace **every** occurrence; chains. `pat` a `String` → literal (`repl` must then be a `String`; a `Function` `repl` raises `TypeError`); `pat` a `Regex` (incl. `re'…'`) → regex, so `repl` may be a `$1` / `$<name>` template or a `fn (Match) -> String`. A stdlib helper reached by UFCS — `s.replace(p, r)` is `replace(s, p, r)`. |
| `s.contains(sub: StringLike) -> Bool`           | Whether `sub` appears anywhere. Empty `sub` → `true`. |
| `s.count(sub: StringLike) -> Long`              | Non-overlapping occurrences of `sub`, so `"aaaa".count("aa")` is `2`. Empty `sub` → `0`, matching `split("")` yielding the receiver whole. Literal only — a compiled `Regex` counts its own matches. |
| `s.starts_with(prefix: StringLike) -> Bool`     | Whether `s` begins with `prefix`.    |
| `s.ends_with(suffix: StringLike) -> Bool`       | Whether `s` ends with `suffix`.      |
| `s.index_of(sub: StringLike, start: Long = 0) -> Long` | Byte offset of the first `sub` at or after `start`, or `-1` — the same "-1 means absent" convention `Array.index_of` uses. A negative `start` counts from the end, like `slice`'s indices. |
| `s.last_index_of(sub: StringLike) -> Long`      | Byte offset of the last `sub`, or `-1`. |
| `s.strip_prefix(prefix: StringLike) -> String`  | `s` without that exact prefix, or `s` unchanged when it is not there. Unlike `trim_start(chars)`, which trims a *set* of scalars, this matches the whole affix once. |
| `s.strip_suffix(suffix: StringLike) -> String`  | `s` without that exact suffix, or `s` unchanged. |
| `s.replace_first(pat: String \| Regex, repl: String \| Function) -> String` | Like `replace`, but only the first occurrence. Same `pat`/`repl` rules. |
| `s.is_digit() -> Bool`                          | Whether `s` is non-empty AND every scalar is a decimal digit (General_Category `Nd`, so fullwidth `'１２３'` counts). |
| `s.is_alpha() -> Bool`                          | Non-empty and every scalar is `Alphabetic`. |
| `s.is_alnum() -> Bool`                          | Non-empty and every scalar is `Alphabetic` or a number. |
| `s.is_space() -> Bool`                          | Non-empty and every scalar is `White_Space`. |
| `s.is_ascii() -> Bool`                          | Non-empty and every byte is below `0x80`. Empty is `false` here too — one rule for the whole `is_*` family rather than a per-method exception. |
| `s.slice(start: Long, end: Long) -> StringView` | Substring `[start, end)` borrowing from the receiver's bytes. Negative indices count from end; `start` clamped to `[0, size()]`, `end` to `[start, size()]`. |
| `s.view() -> StringView`                        | A view aliasing the receiver's bytes (no copy). |
| `s.to_string() -> String`                       | Materialize an owning `String` (no-op for `String`; copies for `StringView`). |
| `s.iter() -> Iterator<StringView>`              | Lazy walk yielding **one-scalar `StringView`s** (UTF-8 scalar). What `for c in s { ... }` uses internally. Invalid bytes yield as one-byte substrings. |
| `s.code_points() -> Iterator<Long>`             | Lazy walk yielding **Unicode scalar values** as `Long` (`U+0000`–`U+10FFFF`). For numeric / range / classification work where the per-scalar allocation of `iter` is wasteful. A byte that starts no well-formed UTF-8 sequence yields `0xFFFD` (U+FFFD REPLACEMENT CHARACTER, `65533`) and the walk moves on by that one byte, the split `iter` makes; `code_point_indices` says which byte it was. |
| `s.code_point_indices() -> Iterator<Tuple>`     | Lazy walk yielding `(offset, code point)` pairs, Rust's `char_indices`: the code points of `code_points`, each with the byte offset it starts at, the offset `slice`, `index_of` and `byte_at` count in. `for (at, c) in s.code_point_indices() { ... }`. The offsets advance by the bytes each scalar takes, an invalid byte's one included. |
| `s.graphemes() -> Iterator<StringView>`         | Lazy walk yielding **Extended Grapheme Clusters** (UAX #29) — one user-perceived character per step (e.g. an emoji ZWJ sequence is a single element). |
| `s.words() -> Iterator<Tuple>`                  | Lazy walk yielding **UAX #29 word boundary** segments as `(text, is_word)` pairs — every run between two boundaries is its own segment, including whitespace/punctuation runs; `is_word` is `true` when the segment holds at least one alphabetic or numeric scalar. Filter to real words: `s.words().filter(\|(_, w)\| w).map(\|(t, _)\| t)`. |
| `s.sentences() -> Iterator<StringView>`         | Lazy walk yielding **UAX #29 sentence boundary** segments — one sentence per step, trailing whitespace stays attached to the sentence before it. |
| `s.bytes() -> Iterator<Long>`                   | Lazy walk yielding the receiver's **raw UTF-8 bytes** as `Long` (`0`–`255`), one byte per step — no decoding, unlike `code_points`. For when the encoding itself is wanted (hashing, tokenizer vocabularies, wire formats). |
| `s.byte_at(i: Long) -> Long`                    | The byte at offset `i` as a `Long` (`0`–`255`), read in place: unlike `String.unpack('u8', s, i, 1)[0]` it builds no Array, and a `StringView` is not copied. A negative `i` counts from the end, as `a[-1]` does; past either end is an `IndexError`. |
| `String.from_code_point(cp: Long) -> String`    | The inverse of `code_points()`: one Unicode scalar value in, a one-character `String` out. Raises `ValueError` for `cp` above `U+10FFFF` or in the surrogate range `U+D800`–`U+DFFF` — the same boundary the `\u`/`\U` literal escapes (§2, Literals) reject at parse time. |
| `String.from_code_points(cps: Array) -> String` | The plural inverse of `code_points()`: an `Array` of Unicode scalar values in, a `String` out. Each element passes through the same check as `from_code_point`, so `String.from_code_points([cp]) == String.from_code_point(cp)`; a non-`Long` element is a `TypeError`, an out-of-range one a `ValueError`. |
| `String.from_bytes(bytes: Array) -> String`     | The inverse of `bytes()`: an `Array` of raw byte values (`0`–`255`) in, a `String` out. **No UTF-8 validation**, and no error on malformed input: culebra `String`s tolerate invalid UTF-8 (same as `iter()`), so `String.from_bytes(s.bytes().collect()) == s` holds for every `String`, including ones with invalid sequences. A non-`Long` element is a `TypeError`, an out-of-range one (outside `0`–`255`) a `ValueError`. |
| `String.pack(type: String \| Class, values: Array, endian: String = "little") -> String` | Each element of `values` as one fixed-width scalar of `type` — or one record of a `@packable` class — laid end to end: the bytes a binary file or protocol stores. See [Binary data](#binary-data-stringpack--stringunpack) below. |
| `String.unpack(type: String \| Class, data: StringLike, at: Long = 0, count: Long? = nil, into: Array? = nil, endian: String = "little") -> Array` | The inverse of `pack`: elements of `type` read from byte `at` of `data` — `count` of them, as many as `into` holds, or else every remaining byte. |
| `String.pack_size(type: String \| Class) -> Long` | The bytes one element of `type` takes: `2` for `"u16"`, a record's field widths summed. |

```culebra
# 'é' is 2 UTF-8 bytes, so 'café' is 5 bytes
inspect('café'.bytes().collect())                    # => [99, 97, 102, 195, 169]
inspect(String.from_code_point(233))                  # => 'é'
inspect(String.from_bytes([99, 97, 102, 195, 169]))   # => 'café'
inspect(String.from_code_points([99, 97, 102, 233]))  # => 'café'
```

#### Binary data: `String.pack` / `String.unpack`

`String.pack` turns an `Array` of numbers into the bytes a binary file
format or a network protocol holds them as, one fixed-width scalar per
element; `String.unpack` reads them back. `type` names the scalar:

| `type` | Bytes | Element |
|---|---|---|
| `"u8"` / `"i8"` | 1 | `Long`, `0`–`255` / `-128`–`127` |
| `"u16"` / `"i16"` | 2 | `Long`, `0`–`65535` / `-32768`–`32767` |
| `"u32"` / `"i32"` | 4 | `Long`, `0`–`4294967295` / `-2147483648`–`2147483647` |
| `"i64"` | 8 | any `Long` |
| `"f32"` | 4 | `Float` (IEEE binary32); `pack` rounds the way `Math.f32` does and takes a `Long` too |
| `"f64"` | 8 | `Float`; `pack` takes a `Long` too |
| `"bool"` | 1 | `Bool`, written as `1` / `0`; any nonzero byte reads as `true` |

There is no `"u64"`: its upper half does not fit in a `Long`, and `"i64"`
carries the same 64 bits. `endian:` is `"little"` (the default — the
order x86 and ARM keep in memory, and what most file formats use) or
`"big"` (network byte order).

`pack` checks every element: an element of the wrong type is a
`TypeError`, a value outside the type's range a `ValueError` — it is not
truncated — and both messages give the element's index.
`String.pack("u8", a)` is `String.from_bytes(a)`.

`unpack` starts at byte `at` and reads `count` scalars. Without `count`
it reads every remaining byte, which must then be a whole number of
scalars (a `ValueError` otherwise). `into:` writes the scalars over an
existing `Array` instead of making a new one — as many as it holds — and
returns that same `Array`, for an array other code also refers to. An
`at` outside `data`, or a read past its end, is an `IndexError`; giving
both `count` and `into` is a `ValueError`. `data` may be a `StringView`,
so a `slice` is read without a copy. One byte is `s.byte_at(i)`, which
builds no `Array` to hold it.

```culebra
let b = String.pack("u16", [1, 256, 65535])
inspect(b.bytes().collect())  # => [1, 0, 0, 1, 255, 255]
inspect(String.unpack("u16", b))  # => [1, 256, 65535]
inspect(String.pack("u32", [1], endian: "big").bytes().collect())  # => [0, 0, 0, 1]

# a u32 count, then that many i16 samples
let data = String.pack("u32", [3]) + String.pack("i16", [-1, 0, 1])
let n = String.unpack("u32", data, count: 1)[0]
inspect(String.unpack("i16", data, at: 4, count: n))  # => [-1, 0, 1]

let samples = [0, 0, 0]
String.unpack("i16", data, at: 4, into: samples)
inspect(samples)  # => [-1, 0, 1]
```

`type` may also be a `@packable` class: each element is then one record,
its fields in declaration order with no padding, each in the byte order
`endian:` names — a file header, a packet, a table row. `unpack` builds
each record without running `new`, since a record's fields are all of it.
Which fields a record can carry, and what they turn into, is in the
standard library's [records as bytes](stdlib.md#records-as-bytes-stringpack).
`String.pack_size(type)` answers how many bytes one element takes, which
is what a read of exactly one record from a file or a socket needs.

```culebra
@packable
class Idx {
  magic: UInt32
  count: UInt32
}
let raw = String.pack("u32", [2049, 60000], endian: "big")
let h = String.unpack(Idx, raw, count: 1, endian: "big")[0]
inspect([h.magic, h.count])  # => [2049, 60000]
inspect(String.pack_size(Idx))  # => 8
```

#### StringView

`StringView` is a borrowed view over an owning `String`'s bytes.
`slice` / `split` / `view` / `iter` / `graphemes` / `sentences` return
`StringView` instead of `String` to avoid per-call copies (`words`
yields a `StringView` too, inside each `(text, is_word)` tuple). The
view keeps its
source alive (shared ownership), so a view outlives the temp that
created it:

```culebra
let v = 'hello world'.slice(6, 11)
inspect(v)  # => 'world'
# Equality is by bytes, so a view compares equal to a String:
inspect(v == 'world')  # => true
inspect(type_of(v))    # => 'StringView'
# to_string() materializes an owned String:
inspect(v.to_string())  # => 'world'
```

Use `.to_string()` when you need an owning `String` (storing in a
data structure, returning from a long-lived function, etc.).

A `StringView` is a `String`: every `String` annotation accepts one (a
parameter, a stdlib function's included, a return type, `let`, a
field), and so do `x is String` and a `s: String` pattern. Only
`type_of`, which answers `'StringView'`, and an annotation or pattern
naming `StringView`, which accepts a view alone, tell the two apart. In a
multimethod a `StringView` overload outranks a `String` one for a view
(§20).

```culebra
fn initial(s: String) -> String { s.slice(0, 1) }
let word = 'hello world'.split(' ')[1]
inspect(word is String)  # => true
inspect(initial(word))   # => 'w'
```

**Known limitation** (cycle B): calling `.contains()` / `.starts_with()`
/ `.ends_with()` etc. on a `StringView` materializes a temporary cstr
copy per call. It is reclaimed by the tracing collector like any other
`String` (§17), not leaked, but hot-looping over a large sequence of
views still means avoidable per-call allocation — materialize the view
once with `.to_string()` in that case. (Object-key normalization
between `String` and `StringView` is not a limitation — see §18.3.)

```culebra
inspect('hello'.size())              # => 5
inspect('HeLLo'.lower())             # => 'hello'
inspect('  hi  '.trim())             # => 'hi'
inspect('a,b,c'.split(','))          # => ['a', 'b', 'c']
inspect('hello'.slice(1, 4))         # => 'ell'
inspect('hello'.slice(-3, -1))       # => 'll'
inspect('hello world'.truncate(8))   # => 'hello...'
inspect(''.presence() ?? 'default')  # => 'default'

# Three views of the same string: bytes, scalars, clusters
inspect('café'.size())                 # => 5
inspect('café'.code_points().count())  # => 4
inspect('café'.graphemes().count())    # => 4

# Emoji ZWJ sequence: 5 scalars, 1 grapheme
inspect('👨‍👩‍👧'.code_points().count())  # => 5
inspect('👨‍👩‍👧'.graphemes().count())    # => 1

# Numeric ops via code_points
upper = 'Hello World'.code_points().filter(fn (cp) {
  cp >= 65 && cp <= 90
}).count()  # 2 ('H', 'W')

# Word segments (UAX #29): whitespace/punctuation are their own
# segments too, so filter on `is_word` to keep only the real words
inspect('Hello, world!'.words().collect())
# => [('Hello', true), (',', false), (' ', false), ('world', true), ('!', false)]
inspect('Hello, world!'.words().filter(|(_, w)| w).map(|(t, _)| t).collect())
# => ['Hello', 'world']

# Sentence segments (UAX #29): trailing whitespace stays with the
# sentence before it
inspect('Hello. World.'.sentences().collect())  # => ['Hello. ', 'World.']
```

These iterators **decode the source string on demand**: each `next()`
only touches as much of the UTF-8 buffer as that step needs.
`s.graphemes().take(3).collect()` on a multi-megabyte `s` therefore
reads only enough bytes to resolve the first three clusters — `words`
and `sentences` share the same windowed-decode implementation, just
feeding it a different boundary rule. The per-iterator state (decode
offset, lookahead buffer) is independent, so multiple iterators
derived from the same String walk in parallel without interfering
with each other.

**JIT**: `iter` / `code_points` / `graphemes` / `words` / `sentences`
return iterator Objects that the JIT drives through the same protocol
path as user-defined
iterators. Semantics match the VM's; throughput is dominated
by the per-step closure dispatch. For maximum speed over Arrays and
direct String scalars, prefer `for c in s { ... }` (native loop).

### 18.2 Array methods

Methods marked **mutating** modify the receiver in place and return
`nil` (except `pop` and `remove_at`, which return the removed
element); others return a new `Array` and leave the receiver
unchanged.

A callback that mutates the receiver is allowed, and the walk follows
the live array: the size is re-read before every step, so the walk ends
where the array ends. Shrinking the receiver ends the walk early;
growing it keeps the walk going. This is the same rule `for x in a`
follows (§12), and it covers `map`, `filter`, `for_each`, `reduce`,
`find`, `any`, `all`, and `flat_map`.

```culebra
mut a = [1, 2, 3, 4]
mut seen = []
a.for_each(fn (x) {
  seen.push(x)
  a.pop()
})
inspect(seen)  # => [1, 2]
```

| Signature                                   | Description                           |
|---------------------------------------------|---------------------------------------|
| `a.size() -> Long`                          | Number of elements.                   |
| `a.empty() -> Bool`                          | Whether `size() == 0`.                |
| `a.presence() -> Array \| Nil`               | `a` unchanged (same Array, not a copy) if non-empty, else `nil` — pairs with `??`/`?.` for "use it if there's anything there" (`xs.presence()?.join(",") ?? default`). |
| `a.push(x: Any) -> Nil` *(mutating)*        | Append `x` to the end.                |
| `a.pop() -> Any` *(mutating)*               | Remove and return the last element. `nil` if empty. |
| `a.clear() -> Nil` *(mutating)*             | Remove every element. |
| `a.extend(other: Array) -> Nil` *(mutating)* | Append every element of `other`. `a.extend(a)` appends the elements `a` had on entry. For `Tuple` / `Set` sources use spread (§9). |
| `a.insert(i: Long, x: Any) -> Nil` *(mutating)* | Insert `x` at position `i`, shifting the rest right. Negative `i` counts from the end, like `a[i]`; `i == a.size()` is the append slot. Out of range raises `IndexError`. |
| `a.remove_at(i: Long) -> Any` *(mutating)*  | Remove the element at `i` and return it, shifting the rest left. Negative `i` counts from the end. Unlike `insert`, `i == a.size()` is out of range — raises `IndexError`, as does any `i` on an empty array. |
| `a.get(i: Long, fallback: Any) -> Any`      | The element at `i` (negative counts from the end, like `a[i]`), or `fallback` if out of range. Read-only, never throws. |
| `a.slice(start: Long, end: Long) -> Array`  | Shallow subarray `[start, end)`. Same clamping as `String.slice`. |
| `a.join(sep: String) -> String`             | Concatenate elements via `to_string` (strings unquoted), separated by `sep`. |
| `a.contains(v: Any) -> Bool`                | Whether `v == elem` for some element — by `==`'s own rule, an element's `__eq__` / `eq` included. |
| `a.index_of(v: Any) -> Long`                | Index of first equal element, else `-1`. |
| `a.last_index_of(v: Any) -> Long`           | Index of the last equal element, else `-1`. |
| `a.reverse() -> Nil` *(mutating)*           | Reverse in place.                     |
| `a.reversed() -> Array`                     | A fresh Array of the elements, last first; `a` stays as it was. A Range has one too, an Iterator (§12, `for` ... `in`). |
| `a.distinct() -> Array`                     | A fresh Array of each element's first occurrence (what other languages call `unique`); elements must be hashable. |
| `a.flatten() -> Array`                      | A fresh Array with one level of nesting removed; each element must be iterable, as for `flat_map`. |
| `a.map(f: Function) -> Array`               | New array of `f(x)` for each element. `f` must take one parameter. |
| `a.filter(p: Function) -> Array`            | New array of elements for which `p(x)` is truthy. `p` must take one parameter. |
| `a.for_each(f: Function) -> Nil`            | Call `f(x)` for each element for side effects. `f` must take one parameter. |
| `a.reduce(init: Any, f: Function) -> Any`   | Fold: start with `init`, apply `acc = f(acc, x)` for each element, return final `acc`. `f` must take two parameters. |
| `a.find(p: Function) -> Any`                | First element for which `p(x)` is truthy, else `nil`. `p` must take one parameter. |
| `a.any(p: Function) -> Bool`                | `true` if `p(x)` is truthy for any element, else `false`. `p` must take one parameter. |
| `a.all(p: Function) -> Bool`                | `true` if `p(x)` is truthy for every element (or if empty), else `false`. `p` must take one parameter. |
| `a.flat_map(f: Function) -> Array`          | Concatenate `f(x)` for each element; each `f(x)` must be an `Array`. `f` must take one parameter. |
| `a.sum() -> Long \| Float`                  | Sum of all elements, each `Long` or `Float`. Stays `Long` while every element is a `Long`, becomes `Float` once any element is one. Empty → `0`. |
| `a.product() -> Long \| Float`              | Product of all elements, promoting like `sum`. Empty → `1`. |
| `a.min() -> Any`                            | Smallest element. Elements compare by the same rule as `<` (§5), so numbers, Strings, Tuples and Objects with `cmp` / `__lt__` all work, and a pair `<` refuses throws. The element itself is returned, so its own type survives, and ties keep the earlier element. Throws on empty. |
| `a.max() -> Any`                            | Largest element. Same rule as `min`. |
| `a.min_by(f: Function) -> Any`              | Element whose key `f(x)` is smallest; `f` must take one parameter, and the keys compare by the same rule as `<` — a Tuple key orders by several things at once. Each key is computed once, and ties keep the earlier element. Throws on empty. |
| `a.max_by(f: Function) -> Any`              | Element whose key `f(x)` is largest. Same rules as `min_by`. |
| `a.collect() -> Array`, `a.to_array() -> Array` | A fresh copy of the Array. Every value that walks has both names for "as an Array" (§18.5), so a chain can end in either whatever it started from. |
| `a.to_set() -> Set`                         | Fresh `Set` of the elements in first-seen order, duplicates dropped. This is how a `Set` is built from a collection; `Set(a, b)` builds one from values. Unhashable elements throw. |
| `a.to_tuple() -> Tuple`                     | Fresh `Tuple` of the elements in order. A Tuple hashes when its elements do, so this is how values whose count is known only at run time become one Set member or Object key: `seen.add(row.to_tuple())`. |
| `a.to_object() -> Object`                   | Fresh `Object` from `(key, value)` tuples — the inverse of `Object.iter()`, so a table can be built as an expression instead of a `mut` + loop. Keys keep first-seen order and a repeat overwrites in place (last value, first position). Entries are **mutable**, like `group_by`'s and any other key inserted at runtime. An element that is not a 2-tuple raises `TypeError`; an unhashable key throws like any other. |
| `a.group_by(f: Function) -> Object`         | Buckets elements into Arrays keyed by `f(x)`, in first-seen key order; `f` must take one parameter and return a hashable key. |
| `a.partition(p: Function) -> Tuple`         | One-pass split into `(matching, non_matching)`, order preserved in both halves. `p` must take one parameter. Destructures: `let (yes, no) = xs.partition(p)`. |
| `a.partition_point(p: Function) -> Long`    | Binary search (Rust's `partition_point`, Python's `bisect`): for a `p` that holds over a prefix of the Array and fails over the rest, the index of the first element where it fails, or `size()` when it holds for all. Calls `p` about log2(n) times, so on a sorted Array `xs.partition_point(\|x\| x < key)` is where `key` goes. `p` must take one parameter; its result counts as `filter`'s does. A Range has one too (§12, `for` ... `in`). |
| `a.unzip() -> Tuple`                        | Split `(a, b)` pairs into `(Array, Array)` — the inverse of `zip`. Each element must be a 2-element `Tuple` or a `{first, second}` Object (either pair spelling is accepted); anything else raises `TypeError`. Destructures: `let (xs, ys) = pairs.unzip()`. |
| `a.sort(reverse: Bool = false) -> Nil` *(mutating)* | Stable-sort in place in natural order — elements compare by the same rule as `<`, so an Object's `__lt__` / `cmp` is honored (a `Path` array sorts) and incomparable elements throw (leaving the array as it was). Keyword-only `reverse: true` sorts descending (still stable). |
| `a.sorted(reverse: Bool = false) -> Array` | Like `sort` but returns a new sorted Array, leaving the receiver unchanged — so it chains (`xs.sorted().join(",")`). `reverse: true` for stable descending. |
| `a.sort_by(f: Function, reverse: Bool = false) -> Nil` *(mutating)* | Stable-sort in place using `f(x)` as the comparison key (ascending). `f` must take one parameter; the keys compare by the same rule as `<`, so a key can be a number, a String, a Tuple (to order by several things at once: `\|n\| (n.bar, n.beat)`) or an Object with `cmp` / `__lt__`; `desc(k)` (§19) turns one part of a Tuple key round. Keyword-only `reverse: true` sorts descending (still stable). |
| `a.sorted_by(f: Function, reverse: Bool = false) -> Array` | Like `sort_by` but returns a new sorted Array, leaving the receiver unchanged — so it chains (`xs.sorted_by(f).join(",")`). `reverse: true` for stable descending. |

```culebra
mut a = [1, 2, 3]
a.push(4)
inspect(a.pop())  # => 4
a.extend([9, 8])
inspect(a)  # => [1, 2, 3, 9, 8]
a.insert(0, 0)
inspect(a)                             # => [0, 1, 2, 3, 9, 8]
inspect(a.remove_at(-1))               # => 8
inspect([1, 2] + [3])                  # => [1, 2, 3]
inspect([10, 20, 30, 40].slice(1, 3))  # => [20, 30]
inspect(['a', 'b', 'c'].join('-'))     # => 'a-b-c'
inspect([1, 2, 3].contains(2))         # => true
inspect([10, 20, 30].index_of(99))     # => -1
inspect([].presence() ?? 'default')    # => 'default'

inspect([1, 2, 3].map(fn (x) {
  x * x
}))  # => [1, 4, 9]
inspect([1, 2, 3, 4].filter(fn (x) {
  x % 2 == 0
}))  # => [2, 4]
inspect([1, 2, 3, 4].reduce(0, fn (acc, x) {
  acc + x
}))  # => 10

inspect([3, 1, 4, 1, 5].find(fn (x) {
  x > 3
}))  # => 4
inspect([1, 2, 3].any(fn (x) {
  x > 2
}))  # => true
inspect([1, 2, 3].all(fn (x) {
  x > 0
}))  # => true
inspect([1, 2, 3].flat_map(fn (x) {
  [x, x * 10]
}))  # => [1, 10, 2, 20, 3, 30]

mut words = ['banana', 'fig', 'apple']
words.sort_by(fn (s) {
  s.size()
})
inspect(words)  # => ['fig', 'apple', 'banana']
```

**Callback arity.** A higher-order method calls its callback with a fixed
number of arguments (one for `map` / `filter` / `find` / …, two for
`reduce`), and the callback must accept exactly that many. A function with
the wrong fixed arity is a `TypeError` — checked once before iterating, so it
fails even on an empty receiver:

```culebra
[1, 2, 3].reduce(0, |x| x)  # !! reduce expects a 2-parameter function
```

```culebra
[1, 2, 3].map(fn (a, b) {
  a
})  # !! map expects a 1-parameter function
```

A `*args` callback absorbs whatever it is given, so it works at any arity —
the per-call arguments arrive as the rest Array:

```culebra
inspect([10, 20].map(fn (*xs) {
  xs.size()
}))  # => [1, 1]
inspect([1, 2, 3].reduce(0, fn (a, *xs) {
  a + xs.size()
}))  # => 3
```

This is why `range` / `iota` (variadic builtins) can be passed directly as
callbacks. The rule is identical under the VM, `--jit`, and AOT.

**Callback parameter types.** A type annotation on a callback parameter is
enforced on every invocation, exactly like a direct call — the first
wrong-typed element raises a `TypeError`:

```culebra
[1, 'x'].map(fn (v: Long) {
  v * 2
})  # !! parameter 'v' expects Long
```

### 18.3 Object methods

| Signature                        | Description                                |
|----------------------------------|--------------------------------------------|
| `o.size() -> Long`               | Number of own properties.                  |
| `o.empty() -> Bool`               | Whether `size() == 0`.                     |
| `o.presence() -> Object \| Nil`  | `o` unchanged (same Object, not a copy) if non-empty, else `nil` — pairs with `??`/`?.` for "use it if there's anything there". |
| `o.keys() -> Array`              | `Array` of keys in insertion order (matches display order — §8). |
| `o.values() -> Iterator`        | Lazy iterator of values in insertion order — the value-only view of `o.iter()` (which yields `(key, value)` pairs). Chains / `collect`s like any iterator. |
| `o.has(key: String) -> Bool`     | Whether `o` has an own property named `key`, or (for a class instance) a method of that name. Ignores built-in method names. |
| `o.get(key, fallback) -> Any`  | The value for `key`, or `fallback` if absent. Read-only — never inserts. |
| `o.get_or_put(key, init) -> Any` *(mutating)* | The value for `key`; on a miss, store `init` and return it (sharing storage, so `o.get_or_put(k, [] ).push(x)` grows the stored array). When `init` is a function it is called lazily — only a miss pays for it: `o.get_or_put(k, || [])`. |
| `o.remove(key: String) -> Nil` *(mutating)* | Delete the property named `key` if present. |

A `String` and a byte-equal `StringView` (e.g. `s[0..2]`) are the **same key** — they hit the same slot across every operation above and `o[key] = v`.

```culebra
o = {b: 2, a: 1, c: 3}
# keys() and values() both walk in insertion order:
inspect(o.keys())              # => ['b', 'a', 'c']
inspect(o.values().collect())  # => [2, 1, 3]
inspect(o.has('a'))            # => true
# An absent key yields the fallback and is not inserted:
inspect(o.get('z', 0))  # => 0

# Group items by their first letter (StringView keys):
mut groups = {}
for w in ['apple', 'avocado', 'banana'] {
  groups.get_or_put(w[0..1], || []).push(w)
}
inspect(groups)  # => {mut a: ['apple', 'avocado'], mut b: ['banana']}

mut p = {a: 1, b: 2}
p.remove('a')
inspect(p)  # => {b: 2}
```

`o.iter()` yields `(key, value)` tuples and `to_object()` consumes them, so
a whole table is one expression — no `mut` accumulator to declare:

```culebra
mut prices = {apple: 100, banana: 80}
# Remap the values:
inspect(prices.iter().map(|(k, v)| (k, v * 2)).to_object())
# => {mut apple: 200, mut banana: 160}
# Invert it:
inspect(prices.iter().map(|(k, v)| (v, k)).to_object())
# => {mut 100: 'apple', mut 80: 'banana'}
```

### 18.4 Special identifiers

| Identifier | Visibility               | Meaning                              |
|------------|--------------------------|--------------------------------------|
| `fn`       | Inside every function    | The currently-executing function.    |
| `self`     | Inside method calls      | The method's receiver.               |

### 18.5 Iterator protocol

`for x in expr { ... }` (§12) requires `expr` to participate in the
iterator protocol. The protocol uses three **well-known method names**
on `Object` (and its subtype `Array`), with a `has_next` check in front
of each `next`:

| Method | Shape | Called on | Returns |
|---|---|---|---|
| `iter` | `fn () -> Object` | an **Iterable** | an **Iterator** (may be `self`) |
| `has_next` | `fn () -> Bool` | an **Iterator** | whether another element is available |
| `next` | `fn () -> Any` | an **Iterator** | the next element (called only when `has_next()` was truthy) |

A built-in iterator called past its end yields `nil` rather than
raising, the same as a drained generator. Since `nil` is also a
perfectly good element, check `has_next()` to tell the two apart.

**Contract, enforced at property assignment**: binding `iter`,
`has_next` or `next` to a function that takes arguments raises a
`DropContractError` where the name is bound: at the method's name in a
class or a trait, at the key in an object literal, at the assignment for
`o.name = f` (mirrors the `__drop__` contract — §17). The message says
what the runtime does with the name (for `next`, that a `for` calls it
for each element). The names are the protocol's, so a method that takes
arguments needs another one:

```culebra
# !! DropContractError: 'next' must be a Function taking no arguments
class Machine {
  next(state) {
    state
  }
}
```

A value that is not a `Function` is data and binds like any property; it
is never a protocol member, so an `Object` that merely has a `next` key
is not an iterator, and one whose `iter` key holds data is walked by its
keys. A lookalike field (`has_next_at`) was never affected.

**Checked when the iterator is opened**: the `for`-in head validates
before the first step, and a lazy chain validates when a terminal
(`collect`, `count`, ...) first drives it — building the chain pulls
nothing, so that is where the error appears:

| Situation | Error | Reported at |
|---|---|---|
| `iter()` returned a non-`Object` | `TypeError: iter() did not return an Object` | the iterable expression |
| iterator missing `has_next` or `next` | `TypeError: iterator missing has_next()/next()` | the iterable expression, or the terminal that drove the chain |

A built-in iterator is a handle: its methods are read and called like any
`Object`'s, and it has no entries: `keys()` is empty, and assigning to it
or `remove` raises a `TypeError`. It prints as `[Iterator]`. An iterator that
steps another way is an `Object` or a class of the program's own.

**Optional `dispose`**: if the iterator has a zero-arity `dispose`, it
is called on every exit path — normal drain, `break`, early `return`, or
an exception leaving the loop, whichever side raised it: the loop body,
`has_next()` / `next()`, or a generator body that throws while suspended.
Generators use it to run the defers registered inside a suspended body.
It runs after the iteration's own bindings are released, so the loop
variable's and the body's `__drop__`s precede it on every exit alike. A
`dispose` that itself throws while an exception is already unwinding is
swallowed, so the enclosing `catch` still sees the original error — and
a loop variable whose pattern did not match the element is such an
exception, so the mismatch is the error that reaches the `catch`.

The same contract covers the **terminal iterator methods**: whoever
drives the protocol closes it. Every terminal — draining
(`collect`, `count`, ...), early-exiting (`find`, `any`, `first`, ...),
or one that throws mid-drain (from its callback or the producer) —
calls `dispose` exactly once on the way out, after the result is
computed and before it is handed back. On the throwing paths the
original error propagates and a throwing `dispose` is swallowed; on a
successful drain a throwing `dispose` propagates, like `break`.

A lazy chain is one iterator from the consumer's side, so closing it closes
its source: `map` / `filter` / `take` / `zip` / … forward `dispose` to the
iterator(s) they pull from (both, for the two-source combinators). So
`for x in gen().map(f) { break }` runs `gen()`'s defers just like
`for x in gen() { break }` does. A chain over a source with no `dispose`
carries none itself.

An iterator the standard library makes cannot be stepped again while one
of its steps is running. If code the step runs (a callback, an inner
iterator, a `__drop__`, a handler's clause) calls `has_next()` or `next()` on
the same iterator, or walks it, that call raises `ValueError: iterator
already running`, as resuming a running generator does. The
iterator steps on once the error has unwound. Stepping it twice in a row
(`it.zip(it)`) or stepping another iterator from a callback is no
re-entry. An iterator class the program writes is its own to guard.

    let countdown = fn (start) {
      mut i = start
      {
        iter:     fn () { self },
        has_next: fn () { i > 0 },
        next:     fn () { let v = i; i = i - 1; v }
      }
    }
    for v in countdown(3) { inspect(v) }   # 3, 2, 1

**Iterators are also Iterables**: an iterator's `iter` should return
itself, so `for x in some_iterator { ... }` works without a separate
Iterable wrapper.

**Built-in iterables**:

| Type | `iter()` yields | Order |
|---|---|---|
| `Array` | elements | index order (0..size-1) |
| `Object` | `(key, value)` tuples | insertion order (matches `o.keys()`) |
| `String` | one-scalar `StringView` per UTF-8 code point | byte order |
| `Set` | members | insertion order |
| `Tuple` | elements | index order |
| `Range` (bounded, `Long`) | its values | from `start`, by `step` |

`String` iteration walks the UTF-8 buffer lazily, so iterating a
100 MB string with `break` after a few steps does not materialize the
rest. The yielded values are 1-scalar `StringView`s, not integer code
points — use `.map` on the iterator to project into whatever shape
you need.

Iterating an `Object` yields `(key, value)` pairs, so the
natural loop is `for k, v in obj` and `obj.iter()` is the entries view
(it chains and `collect`s like any iterator). The single-axis views are
`obj.keys()` (an `Array`) and `obj.values()` (a lazy iterator):

```culebra
for k, v in {a: 1, b: 2} {
  inspect("{k}={v}")
}  # 'a=1' then 'b=2'
for k in {a: 1, b: 2}.keys() {
  inspect(k)
}  # 'a' then 'b'
for v in {a: 1, b: 2}.values() {
  inspect(v)
}  # 1 then 2
```

**Object iter and mutation**: iteration is over a snapshot of the keys
taken at loop start, so mutating the object in the loop body is safe —
there is no fail-fast guard. Keys **added** during the loop
are not visited; keys **removed** are skipped; each value is read **live**
at its step. This makes the setdefault pattern — adding derived entries
while iterating — work without copying. The `for k, v in obj` sugar uses
the same protocol.

```culebra
mut o = {mut x: 1, mut y: 2}
for k, v in o.iter() {
  o[k] = 99
}             # update existing values
inspect(o.x)  # => 99
```

```culebra
mut books = {a: ('alpha', 1)}
for reading, n in books.values() {
  # add aliases while iterating
  if !books.has(reading) {
    books[reading] = (reading, n)
  }
}
inspect(books.has('alpha'))  # => true
```

**Iterator methods**: any Object exposing the iterator interface —
`next` together with `has_next`, or `iter` — picks up the lazy iterator
method set below, which drives the receiver through `has_next()` /
`next()`. This means a user `iter()` result (a plain `{has_next, next}`
object) and a generator (§11 "Generators") chain the same combinators
as a built-in iterator, not just `range`/array iterators. A `Range`, a
`Set` and a `Tuple` have the whole set too (see **Eager vs lazy** below).
Non-terminal methods return a new Iterator; terminal methods consume the
iterator and return a concrete value.

```culebra
fn nums() {
  yield 1
  yield 2
  yield 3
  yield 4
}
inspect(nums().filter(|x| x % 2 == 0).map(|x| x * 10).collect())  # => [20, 40]
```

| Non-terminal | Result | Notes |
|---|---|---|
| `it.map(f)` | Iterator | yields `f(x)` for each upstream `x` |
| `it.filter(p)` | Iterator | yields only `x` where `p(x)` is truthy |
| `it.take(n)` | Iterator | first `n` elements, then `done` |
| `it.skip(n)` | Iterator | discards first `n` elements on first `next()` |
| `it.take_while(p)` | Iterator | yields until the first `p(x)` that is falsy |
| `it.skip_while(p)` | Iterator | discards the leading run where `p(x)` is truthy, then yields the rest unconditionally |
| `it.step_by(n)` | Iterator | the first element, then every `n`-th one after it; `n` must be at least 1 |
| `it.distinct()` | Iterator | first occurrence of each element, later duplicates dropped (elements must be hashable) |
| `it.tap(f)` | Iterator | runs `f(x)` for its side effect and passes `x` through unchanged — a probe for a lazy chain |
| `it.scan(init, f)` | Iterator | running fold: yields `acc = f(acc, x)` at each step, starting from `init`. `init` itself is not yielded, so the output length matches the input's |
| `it.flatten()` | Iterator | removes one level of nesting; each element must be iterable (same coercion as `flat_map`) |
| `it.chunk_by(f)` | Iterator | groups **adjacent** elements sharing a key `f(x)` into Arrays. A key that reappears after a different one starts a new run — unlike `group_by`, which buckets by key regardless of position |
| `it.chunks(n)` | Iterator | groups elements into Arrays of `n` (the last group may be shorter); `n` must be at least 1 |
| `it.windows(n)` | Iterator | sliding window of the last `n` elements as an Array, advancing by one each step; `n` must be at least 1 |
| `it.flat_map(f)` | Iterator | `f(x)` must return an iterable; results concatenated |
| `it.chain(other)` | Iterator | yields `it` then `other` |
| `it.zip(other)` | Iterator | yields `{first, second}` pairs; stops at the shorter side |
| `it.enumerate()` | Iterator | yields `(index, value)` tuples with `index` starting at `0`. Also a direct `Array` method (`arr.enumerate()`) returning a lazy iterator. |

| Terminal | Result | Notes |
|---|---|---|
| `it.collect()` | `Array` | materialize into an Array |
| `it.to_array()` | `Array` | the same as `collect()`: one conversion under the name the other types use |
| `it.sorted(reverse: false)` | `Array` | the elements in ascending order, compared as by `<`; the sort is stable |
| `it.sorted_by(f, reverse: false)` | `Array` | ordered by the key `f(x)`, compared as by `<`; stable, so elements with equal keys keep their order |
| `it.join(sep)` | `String` | concatenate elements with `sep` between them (each rendered as by `to_string`); like `Array.join`, so `xs.map(...).join(",")` needs no intermediate `.collect()` |
| `it.for_each(f)` | `Nil` | invoke `f(x)` for side effects |
| `it.reduce(init, f)` | Any | left fold: `acc = f(acc, x)` starting from `init` |
| `it.find(p)` | Any \| `nil` | first `x` where `p(x)` is truthy, else `nil` |
| `it.any(p)` | `Bool` | `true` if any `p(x)` is truthy |
| `it.all(p)` | `Bool` | `true` if every `p(x)` is truthy (empty → `true`) |
| `it.count()` | `Long` | number of elements consumed (an iterator has no `size()`; see §10) |
| `it.first()` | Any \| `nil` | first element, else `nil`; pulls only one |
| `it.last()` | Any \| `nil` | last element, else `nil` |
| `it.nth(n)` | Any \| `nil` | element at 0-based `n`, else `nil`; pulls only `n + 1`. Negative `n` raises `ValueError` |
| `it.position(p)` | `Long` \| `nil` | 0-based index of the first `x` where `p(x)` is truthy, else `nil` (unlike `Array.index_of`, which answers `-1`) |
| `it.contains(v)` | `Bool` | `true` if some element `== v` (as `Array.contains`) |
| `it.sum()` | `Long` \| `Float` | sum of all elements; `Long` while every element is a `Long`, `Float` once any element is one (empty → `0`) |
| `it.product()` | `Long` \| `Float` | product of all elements, promoting like `sum` (empty → `1`) |
| `it.min()` | Any | smallest element, compared by the same rule as `<`; the element is returned, so its own type survives. Throws on empty |
| `it.max()` | Any | largest element, same rule as `min` |
| `it.min_by(f)` | Any | element with the smallest key `f(x)`, the keys compared by the same rule as `<`; ties keep the earlier one. Throws on empty |
| `it.max_by(f)` | Any | element with the largest key `f(x)`; ties keep the earlier one. Throws on empty |
| `it.to_set()` | `Set` | members in first-seen order, duplicates dropped |
| `it.to_object()` | `Object` | `(key, value)` tuples into an Object — the inverse of `Object.iter()`. Keys in first-seen order, a repeat overwriting in place; entries mutable. A non-2-tuple element raises `TypeError` |
| `it.group_by(f)` | `Object` | buckets elements into Arrays keyed by `f(x)`, in first-seen key order |
| `it.partition(p)` | `Tuple` | `(matching, non_matching)` in one pass, order preserved in both halves |
| `it.unzip()` | `Tuple` | `(Array, Array)` — the inverse of `zip`. Each element must be a 2-element `Tuple` or a `{first, second}` Object (either pair spelling is accepted); anything else raises `TypeError` |

Every terminal disposes the iterator it drove (see **Optional
`dispose`** above), including the early-exiting ones — so after
`it.find(p)` the source is closed, and a follow-up terminal on the same
`it` yields nothing (`[]` from `collect`), exactly as after a `break`:

```culebra
fn g() {
  yield 1
  yield 2
  yield 3
}
let it = g()
inspect(it.find(|x| x == 2))  # => 2
inspect(it.collect())         # => []
```

The `find` also ran `g()`'s defers; the empty second answer is the
disposed source reporting done.

**Eager vs lazy**: the receiver decides, and only an `Array` is eager.
An `Array` has its own `map` / `filter` / `flat_map` / `for_each` /
`reduce` / `find` / `any` / `all` / ... (§18.2), and the ones that give a
sequence give a new `Array`; call `.iter()` first to opt into the lazy
chain. Every other value that walks — an iterator, a `Range`, a `Set`, a
`Tuple` — has the methods of this section, so its `map` / `filter` /
`take` / ... give an Iterator and its terminals answer directly. A
`Range`, `Set` or `Tuple` is walked from the start on each call, as
`x.iter().m()` would be, so it is never used up; a `Range` must be
bounded with `Long` endpoints, as for `for`. `collect()` and `to_array()`
are one conversion under two names, on all of these and on an `Array`
(where it copies), and `sorted()` / `sorted_by(f)` give an `Array`
everywhere. The eager form is the `Array`'s because a chain that
materialises each step is easier to reason about; laziness is what you
ask for when the sequence is large or unbounded.

```culebra
inspect((1..5).map(|x| x * x).collect())         # => [1, 4, 9, 16]
inspect(Set(3, 1, 2).filter(|x| x > 1).to_array())  # => [3, 2]
inspect((3, 1, 2).sorted())                      # => [1, 2, 3]
inspect((0..10 by 3).any(|x| x == 9))            # => true
```

```culebra
# doctest: skip
# Eager: allocates two intermediate Arrays
arr.map(f).filter(g)

# Lazy: single pass, no intermediate Arrays
arr.iter().map(f).filter(g).collect()

# Lazy with early termination: only touches 4 elements
range(1000000).filter(f).map(g).take(4).collect()
```

**User-defined example**:

```culebra
countdown = fn (start) {
  mut i = start
  {
    iter: fn () {
      self
    },  # Iterator is its own Iterable
    has_next: fn () {
      i > 0
    },
    next: fn () {
      v = i
      i -= 1
      v
    },
  }
}

for x in countdown(3) {
  inspect(x)
}  # 3, 2, 1
```

**JIT**: everything in this section — for-in driving the protocol,
user-defined iterators, lazy iterator method chains, `range`,
`String.code_points()` / `.graphemes()`, and Array-eager method
chaining on `[...].map(...).filter(...)` — runs under `--jit` with
VM-equivalent semantics. The Array/String/keys fast paths
stay native (one load per element); iterator-protocol driving pays a
per-step closure dispatch, which is inherent to a dynamic-language
iterator chain. Use `iota` + `Array.map` / `.filter` / `.reduce`
when you want eager materialization and maximum throughput; use
`range` + lazy methods when you want constant-memory streaming.

---

## 19. Core built-in functions

The functions below are part of the language proper: they are bound
into every execution environment as global names. A bare `type_of = 1`
is an `ImmutableError`, but a program's own declaration of the name
(`fn type_of(x) {...}`, `let range = 5`) takes its place. The first group (`to_long` / `to_float` / `to_string`,
`type_of`) is tied to language semantics — source-position errors,
type introspection, and the display convention. The second group
(`range`, `iota`, `grid`) provides the canonical integer-sequence
factories; both backends recognise `range`/`iota` for fusion /
specialisation, and they are the standard form used in `for`-in
loops throughout the language. `repeat` is a related but separate
eager `Array` constructor — `n` copies of one value rather than an
integer sequence. The matcher family (`assert_true` /
`assert_eq` / `assert_throws` / `assert_close` / etc.) is a third
group of globals — see
[`docs/stdlib.md`](stdlib.md) for the full reference. The broader
standard library (namespaced under `Math`, `IO`, `Sys`) is also
documented in `stdlib.md`. Output primitives `inspect`, `print`, and
`println` are globals aliased to the `IO` functions (§22).

All of these globals are **first-class values**: bind one to a variable
or hand it to a higher-order function and it behaves like any closure,
on both backends.

```culebra
inspect([1, 2, 3].map(type_of))                     # => ['Long', 'Long', 'Long']
inspect([1, 2, 3].map(range).map(|r| r.collect()))  # => [[0], [0, 1], [0, 1, 2]]
let f = range
inspect(f(0, 10, step: 2).collect())  # => [0, 2, 4, 6, 8]
```

A direct call is still the fast path; the closure form is used only
when the name appears in value position. `range` / `iota` accept their
1-2 positional bounds and `range`'s keyword-only `step` through that
closure too (`range(0, 10, **{step: 2})` works), with the same
`ArityError` / unknown-keyword diagnostics as the direct call.

### `to_long(v: Any, *, base: Long = 10) -> Long`

Convert `v` to `Long`:

* `Long` → itself.
* `Float` → truncated toward zero.
  `to_long(3.7) == 3`, `to_long(-3.7) == -3`. NaN, an infinity, or a
  value past the Long range (±2⁶³) raises `ValueError`.
* `String` → parsed as a signed integer in `base`; leading/trailing
  whitespace is allowed, anything else fails, and so does an integer past
  the Long range, since a String has no truncation to fall back on.
* Other types raise `TypeError`.

`base` is keyword-only and ranges over 2–36. For base 16 / 8 / 2 the
matching `0x` / `0o` / `0b` prefix is accepted, so a literal copied out
of source parses as itself. Naming a `base` for a non-String `v` is an
error rather than a silently ignored argument — keyword-only also keeps
`to_long` a one-parameter function, so `map(to_long)` still binds.

**Throws**: `TypeError` on a String that is not an integer
(`to_long: 'abc' is not an integer`; with a `base`, `... in base 16`)
or that does not fit (`to_long: '9223372036854775808' does not fit a
Long`), on a non-numeric / non-string argument, or on a `base` given
for one; `ValueError` for a `base` outside 2–36.

```culebra
inspect(to_long('42'))             # => 42
inspect(to_long('-7'))             # => -7
inspect(to_long(3.9))              # => 3
inspect(to_long('ff', base: 16))   # => 255
inspect(to_long('0b1010', base: 2))  # => 10
```

### `to_float(v: Any) -> Float`

Convert `v` to `Float`:

* `Float` → itself.
* `Long` → promoted to `Float` (exact for absolute values up to
  2⁵³; larger magnitudes may lose precision).
* `String` → parsed as a decimal or exponent-form float; leading /
  trailing whitespace is allowed. A number out of range rounds as IEEE
  754 does, like a literal, C's `strtod` and Python's `float()`: past the
  largest Float to an infinity, below the smallest subnormal to `0.0`,
  and in between to the subnormal. Text that is not a number is a
  `TypeError` that shows it (`to_float: 'abc' is not a number`).
* Other types raise `TypeError`.

```culebra
inspect(to_float(3))       # => 3.0
inspect(to_float('1.5'))   # => 1.5
inspect(to_float('1e-5'))  # => 1e-05
inspect(to_float('-1e400'))  # => -inf
inspect(to_float('1e-400'))  # => 0.0
```

### `to_string(v: Any) -> String`

Convert `v` to its display form (same formatting as interpolation
inserts — strings come through unquoted). See §8 for the display
convention. `Float` uses the shortest round-trip decimal and always
carries either a decimal point or an exponent, so the type is
visually distinguishable from `Long`.

```culebra
inspect(to_string(42))      # => '42'
inspect(to_string(1.0))     # => '1.0'
inspect(to_string(1e-5))    # => '1e-05'
inspect(to_string([1, 2]))  # => '[1, 2]'
inspect(to_string('hi'))    # => 'hi'
```

### `class_of(v: Any) -> Object?`

The class object that built `v`, or `nil`. `type_of` answers what a value
is called; this answers with the thing itself — which is where a class's
statics live, and where a decorator that took the class and returned it put
whatever it added. It is the only way to reach either from an instance,
since neither is copied onto one.

```culebra
let mark = fn (cls) {
  cls.marked = true
  cls
}

@mark
class Point {
  new(x, y) {
    self.x = x
    self.y = y
  }
}

let p = Point(4, 5)
inspect(class_of(p) == Point)   # => true
inspect(class_of(p).marked)     # => true
inspect(class_of(p).name)       # => 'Point'
inspect(class_of(p).name == type_of(p))  # => true
```

A class object answers `class_of` with itself, so the read is idempotent.
An enum variant answers with its enum — the object its variants are read
from — and `type_of` names the variant, so the two together say which
variant of which enum a value is:

```culebra
enum Mirroring { Horizontal, Vertical }
enum Shape { Circle(Float), Rect(Float, Float) }

inspect(class_of(Mirroring.Vertical) == Mirroring)  # => true
inspect(class_of(Shape.Circle(1.0)) == Shape)       # => true
inspect(type_of(Shape.Circle(1.0)))                 # => 'Circle'
```

A variant names its enum without keeping it alive, so once nothing else
holds the enum — one declared inside a function that has returned, and
handed out none of its constructors (a constructor read off the enum
holds it) — its variants answer `nil`. So does a variant rebuilt elsewhere:
read back from a `SharedBuffer`, or received from a `Channel` without its
enum. Either way it still prints and compares as its variant. One that came
in the same message as its enum, or was built from that enum there, answers
with the copy of the enum that came. A class instance takes its class along
when its methods name the class, so one received from a `Channel` answers
with a copy of its class then, and `nil` otherwise
([stdlib §12](stdlib.md#12-isolate)).

Everything with no class object of its own answers `nil`, which is more
than it sounds: a plain Object, a primitive, and a `Range`. So
`class_of(v).name` is not a second spelling of `type_of(v)`: only
class-sugar values have both.

```culebra
inspect(class_of(42))        # => nil
inspect(class_of({a: 1}))    # => nil
inspect(class_of(1..3))      # => nil
```

### `same(a: Any, b: Any) -> Bool`

Whether `a` and `b` are one value. For a value that can change — an
Array, an Object, a class instance, a Set, a Function, a Tensor — that
means one object: `same` reads no field and calls no `__eq__`, so two
instances whose fields are equal are `==` but not the same, and an
Array's `index_of`, `contains` and a `Set`, which compare by `==`, cannot
tell them apart where `same` can. A value that cannot change has no
identity apart from what it holds, so `same` compares it by value
within its own type: a `Long` is never the same as a `Float`, `NaN` is
the same as `NaN`, and `0.0` is not the same as `-0.0`; a `String` and
a `StringView` with the same bytes are the same; two Tuples are the
same when their elements are, pair by pair. An instance of a `@value`
class gives up its identity (§21), so it is the same as an instance of
its class whose fields are the same.

```culebra
class Scope {
  names = {}
  new(@parent) {}
}
let a = Scope(nil)
let b = Scope(nil)
inspect(a == b)                                   # => true
inspect(same(a, b))                               # => false
inspect(same(a, a))                               # => true
inspect([a, b].index_of(b))                       # => 0
inspect([a, b].iter().position(|s| same(s, b)))   # => 1
inspect(same(1, 1.0))                             # => false
inspect(same(Math.nan, Math.nan))                 # => true
inspect(same('ab', 'xaby'.slice(1, 3)))           # => true
```

### `desc(x: Any) -> Desc`

`x`, ordered the other way round (Rust's `Reverse`), for one descending
part of a sort key: `rows.sort_by(|r| (desc(r.name), r.age))` sorts by
name descending, then by age ascending. Two `desc` values order as their
`x`s do under `<`, turned round, so a `desc` of text, a Tuple or an
Object with `cmp` works as one of a number does; a `desc` against
anything else raises `TypeError`, as two values of different types do.
Under `==` they compare by `x`. The value is an `Object` of class
`Desc` whose one field, `value`, is `x` and cannot be assigned. Every
sort is stable, so rows whose keys are equal keep their order, `desc`
parts included.

```culebra
inspect(desc(1) < desc(2))                          # => false
inspect(['b', 'c', 'a'].sorted_by(|s| desc(s)))     # => ['c', 'b', 'a']
inspect([3, 1, 2].min_by(|x| desc(x)))              # => 3
inspect(desc('a').value)                            # => 'a'
```

A `desc` is hashable as its `x` is: as a `Set` element or an `Object`
key it hashes and matches by `x` (`hash(desc(x))` is `hash(x)`), so a
key made of `desc` parts dedups and looks up like the plain one. It
conforms to `Eq`, `Hashable` and `Comparable` by what it is (as an
enum variant conforms to `Eq` and `Hashable`), and a `desc` of an
Array raises the Array's own `unhashable type` where a hash is asked.

```culebra
inspect(Set(desc(1), desc(2), desc(1)).size())      # => 2
mut seen = {}
seen[(desc('b'), 1)] = 'row'
inspect(seen[(desc('b'), 1)])                       # => 'row'
inspect([desc(3), desc(3)].distinct().size())       # => 1
```

### `type_of(v: Any) -> String`

Return the name of `v`'s type, in the vocabulary type annotations speak:
one of `'Nil'`, `'Bool'`, `'Long'`, `'Float'`, `'String'`,
`'StringView'`, `'Array'`, `'Object'`, `'Function'`, `'Tensor'`,
`'Tuple'`, `'Set'`, `'Range'` — or, for a value some class built, that
class's own name (an enum variant answers with the variant's). A class
object itself is a `'Class'`. So the set is open, and `type_of(v) == 'T'`
answers the same question `v: T` asks of a parameter, except that an
annotation also accepts a subtype (`Object` accepts any instance) where
this names the exact one. `v is T` (§13) asks the annotation's question
directly.

```culebra
inspect(type_of(42))      # => 'Long'
inspect(type_of(1.5))     # => 'Float'
inspect(type_of('hi'))    # => 'String'
inspect(type_of([1, 2]))  # => 'Array'
inspect(type_of((1, 2)))  # => 'Tuple'
inspect(type_of(Set(1, 2)))  # => 'Set'
inspect(type_of({a: 1}))  # => 'Object'
inspect(type_of(1..3))    # => 'Range'
```

### `range(n: Long, *, step: Long = 1) -> Iterator` / `range(start: Long, end: Long, *, step: Long = 1) -> Iterator`

Lazy integer-sequence factory: returns an Iterator (§18.5) that
yields integers one at a time. Use with `for`-in or iterator method
chains to iterate in **constant additional memory** regardless of
the range size.

* `range(n)` yields `0, 1, ..., n-1`. If `n <= 0`, the iterator
  completes immediately.
* `range(start, end)` yields `start, start+1, ..., end-1`. If
  `start >= end`, completes immediately.
* `step:` is keyword-only. Positive values count up (exclusive end);
  negative values count down (exclusive end). `step: 0` raises
  `ValueError`.

```culebra
for i in range(5) {
  inspect(i)
}  # 0, 1, 2, 3, 4
for i in range(2, 6) {
  inspect(i)
}  # 2, 3, 4, 5
for i in range(0, 10, step: 2) {
  inspect(i)
}  # 0, 2, 4, 6, 8
for i in range(5, 0, step: -1) {
  inspect(i)
}  # 5, 4, 3, 2, 1

# Constant memory even for huge bounds
for i in range(1000000000) {
  if i > 3 {
    break
  }
  inspect(i)
}
```

**JIT**: `range` returns a JIT-native iterator Object, and the
`range(N).<HOF>(...)` method-chain pattern is fused into a direct
counter loop. See §18.5.

`for i in range(n)` and `for i in range(start, end)`, with or without
`step:`, walk the same Long counter as `for i in start..end` on every
engine: no iterator is built. The arguments still evaluate and are
checked as a call's are.

### `iota(n: Long) -> Array` / `iota(start: Long, end: Long) -> Array`

Eager counterpart to `range`: materialise an `Array` of the same
sequence. Named after APL / C++ `std::iota` / Scheme SRFI-1. Prefer
`range` for `for`-in loops; use `iota` when you actually need the
full `Array` (e.g. to index into it, or to pass to a function that
expects an `Array`).

* `iota(n)` returns `[0, 1, ..., n-1]`. If `n <= 0`, an empty array.
* `iota(start, end)` returns `[start, start+1, ..., end-1]`. If
  `start >= end`, an empty array.

```culebra
inspect(iota(3))     # => [0, 1, 2]
inspect(iota(2, 5))  # => [2, 3, 4]
inspect(iota(5, 2))  # => []
```

### `repeat(n: Long, value: Any) -> Array`

Materialise an `Array` of `n` copies of `value`. `n < 0` raises
`ValueError`, and so does an `n` too large to allocate (`repeat() result
is too large`); `n == 0` returns `[]`. Every copy is the same
`value` — if it's a mutable reference (`Array`/`Object`), all `n`
slots alias one instance, the same sharing `[value] * n` gives in
Python or `Array(n).fill(value)` in JavaScript.

```culebra
inspect(repeat(3, 0))    # => [0, 0, 0]
inspect(repeat(0, "x"))  # => []

let shared = repeat(2, [])
shared[0].push(1)
# Both slots are the same Array
inspect(shared)  # => [[1], [1]]
```

### `grid(x_range: Range, y_range: Range) -> Iterator`

Lazy cartesian-product factory over two bounded integer ranges:
returns an Iterator (§18.5) that yields `(x, y)` Tuples, `x` varying
fastest — the same order the nested loop `for y in y_range { for x
in x_range { ... } }` walks, in one line and constant additional
memory. Both arguments must be bounded `Range` values (`a..b` /
`a..=b`, `by` step); an open-ended range or `step: 0` raises the
same errors `for`-in over a Range does. If either range is empty,
the whole product is empty.

```culebra
for (x, y) in grid(0..3, 0..2) {
  inspect((x, y))
}  # (0,0), (1,0), (2,0), (0,1), (1,1), (2,1)
```

```culebra
inspect(grid(0..2, 0..2).collect())
# => [(0, 0), (1, 0), (0, 1), (1, 1)]
# An empty x or y range makes the whole product empty.
inspect(grid(0..0, 0..3).collect())  # => []
```

### `__ARGS__` (variadic catch-all binding)

Inside any function body, the implicit local `__ARGS__` is bound to
an `Array` of positional arguments that overflowed the declared
parameters. Use it when a fn takes a variable number of trailing
values without declaring an explicit `**rest` (which catches
*keyword* args, not positional).

```culebra
let logger = fn (level) {
  inspect("[{level}] " + __ARGS__.join(' '))
}
logger('info', 'building', 'fizzbuzz')  # → '[info] building fizzbuzz'
```

Because that overflow always has somewhere to land, passing a user
function more positional args than it declares is **not** an error —
unlike a built-in, which raises `ArityError` (§15). A bare `*` in the
parameter list is the way to cap positionals on a user function:
overflow past it is a `TypeError` rather than reaching `__ARGS__`.

`__ARGS__` does **not** receive keyword arguments — those go through
the explicit param list or `**rest`. Prefer the explicit `*args`
parameter (see *Parameters*) when you want a *named* overflow binding
and variadic dispatch; `__ARGS__` is the implicit form that always
accompanies it.

### Function introspection

Every `Function` value exposes three read-only properties for
introspection:

| Property        | Type           | Description                                                                 |
|-----------------|----------------|-----------------------------------------------------------------------------|
| `fn.name`       | `String`       | Source-level declaration name (`fn name(...)`) or `""` for anonymous fns    |
| `fn.return_type`| `String`       | Return-type annotation (`fn f() -> X`) or `""` if unannotated               |
| `fn.params`     | `Array<Object>`| Per-parameter metadata; each entry has `name / mut / type / has_default / kw_only / kwargs_rest` |

```culebra
fn greet(name: String, *, prefix = "hi") {
  "{prefix}, {name}"
}

inspect(greet.name)         # => 'greet'
inspect(greet.return_type)  # => ''
let ps = greet.params
inspect(ps.size())          # => 2
inspect(ps[0].name)         # => 'name'
inspect(ps[0].type)         # => 'String'
inspect(ps[1].kw_only)      # => true
inspect(ps[1].has_default)  # => true
```

`fn.params` returns a fresh `Array` each access; mutating it has no
effect on the function. Multifn dispatchers expose the **first
registered method's** signature (overloads after the first do not
appear).

---

## 20. Multimethods

Multiple `fn name(params) body` declarations sharing a name in one scope
form a **multimethod** when their parameters have differing type
annotations (§14). At a call site, the most specifically matching
method is selected based on the runtime types of the arguments.

```
fn area(s: Long)   { s * s }
fn area(s: Float)  { s * s }
fn area(s: String) { s.size() }

area(5)        # → 25     (Long)
area(5.0)      # → 25.0   (Float)
area("hello")  # → 5      (String)
```

Anonymous function expressions `let f = fn(...) {...}` are unaffected.
Multimethods only apply to **`fn name(...)` declarations**.

The overloads of a name belong to the scope that declares them. An `if`
or `cond` arm is a scope of its own (§6), so a `fn name` written in one is
the arm's own function: it does not join the overloads of the scope around
it, and it ends with the arm:

```culebra
fn describe(x: Long) { 'a number' }
if true {
  fn describe(x: String) { 'a string' }
  inspect(describe('hi'))  # => 'a string'
}
inspect(describe(1))       # => 'a number'
# !! DispatchError
describe('hi')
```

**Default parameters and arity.** A method with default parameters
matches any call whose positional-argument count is between its
required count (params without a default) and its total param count;
the unsupplied tail is filled from the defaults. Among equally
type-specific matches, the one that fills fewer parameters by default
wins (a more exact arity is more specific).

A **keyword argument** may also cover a required parameter that the
positional arguments didn't fill — keywords contribute to *which
methods are applicable*. Selection itself still scores on the
positional arguments only, so two overloads that differ solely by a
keyword (or keyword-supplied type) are **ambiguous**, not silently
disambiguated. A required parameter supplied by neither a positional
argument nor a keyword leaves the call unmatched (`DispatchError`).

```
fn at(a, b = 10) { a + b }
at(1)              # → 11   (b defaulted)
at(1, 2)           # → 3
at(1, b: 2)        # → 3    (b by keyword)
at(a: 1, b: 2)     # → 3    (a — required — covered by keyword)
at(b: 9)           # !! DispatchError — required `a` not supplied
```

### Syntax

```
MULTIFN_DECL <- 'fn' IDENTIFIER PARAMETERS RETURN_TYPE? BLOCK
```

When `fn name(...)` appears in statement position, this rule takes
precedence. Anonymous `fn(...) {...}` continues to be an expression
(closure), as before.

### Specificity rules

For each argument *i*, the parameter annotation and the runtime type
of the argument yield a specificity score:

| Annotation                                              | Argument                                 | Score    |
|---------------------------------------------------------|------------------------------------------|----------|
| `Any` (no annotation)                                   | anything                                 | 0        |
| `Object`                                                | class instance (e.g. `Square`, `Circle`) | 1        |
| Exact match (`Long`, `Float`, ..., concrete class name) | same type                                | 2        |
| otherwise                                               | —                                        | no match |

Three more tiers sit between the `Object` row and an exact match,
from least to most specific: a trait the argument conforms to, a union
(`Ok | Err`), and the type the argument's type is part of — the enum
name of a variant argument (`Result`), `String` for a `StringView`
argument. Two sit above an exact match: a qualified variant
(`Result.Ok` beats a bare `Ok`), then a generic that carries type
arguments (`Array<Long>` beats a bare `Array`). `T?` scores at the union
tier whatever `T` would score above it, so a bare `T` always wins over
`T?`.

The per-argument scores form a tuple. A method is selected when its
score tuple is **at least as large as the other in every position and
strictly greater in at least one**. Two tuples that compare equal (with
the same arity) are compared once more by what each union or `T?`
alternative scored before it came down to the union tier, so
`fn f(x: Result.Ok?)` beats `fn f(x: Result?)` for an `Ok`, and
`fn f(s: StringView?)` beats `fn f(s: String?)` for a view. If they are
still equal, an **ambiguous dispatch** error is raised. If two tuples are
incomparable (each wins on some position), the earlier-declared
method takes precedence.

```
fn label(x: Long, y)       { "long-any"  }
fn label(x, y: Long)       { "any-long"  }
fn label(x: Long, y: Long) { "long-long" }   # most specific
fn label(x, y)             { "any-any"   }

label(1, 2)         # → "long-long"
label(1, "x")       # → "long-any"
label("x", 1)       # → "any-long"
label("x", "y")     # → "any-any"
```

### Class instance dispatch

Instances created by `class` declarations (§10) dispatch on their
class name:

```
class Square { new(side) { self.side = side } }
class Circle { new(r)    { self.r    = r    } }

fn shape_area(s: Square) { s.side * s.side }
fn shape_area(c: Circle) { 3.14 * c.r * c.r }

shape_area(Square.new(4))  # → 16
shape_area(Circle.new(2))  # → 12.56
```

Dispatch reads the class the instance was built by (§14); an Object that
merely carries a `class` key is not an instance. The `Object` annotation
is looser and matches any class instance.

### Same-name, same-signature redeclaration

A subsequent declaration whose **parameter type sequence matches an
existing entry exactly** overwrites that entry's body. The semantics
are intended for REPL iteration.

```
fn greet(name: String) { "hi, {name}"    }
fn greet(name: String) { "hello, {name}" }   # overwrites

greet("alice")  # → "hello, alice"
```

Overwriting is confined to one **execution** of the declaring scope. A
declaration inside a function or a loop body builds a fresh overload set
every time it runs, so each body keeps the captures of the activation that
declared it — an earlier `fn` value is never re-pointed at a later run's
bodies. The same holds for the class overload sets below.

```
fn make(tag) {
  fn m(a)    { "{tag}-one" }
  fn m(a, b) { "{tag}-two" }
  m
}
let a = make("A")
let b = make("B")
[a(1), b(1)]  # → ["A-one", "B-one"]
```

### Coexistence with existing features

* Ordinary local bindings `let f = fn(...) {...}` continue to work
  unchanged.
* Method dispatch on `obj.method()` is unaffected. Methods are still
  defined inside a `class` body and called through `self.`.
* A method whose parameters are all `Any` serves as a catch-all.

### Constraints

* **Same-scope declarations.** Overloads are formed by `fn name(...)`
  declarations in the same scope (any scope, §6), and by class methods
  (see above).
* **Errors.** With no matching method the runtime raises
  `no matching method`; with a tie in specificity it raises
  `ambiguous dispatch`. Both raise a catchable `DispatchError` (§15).

### Keyword arguments and multimethods

Dispatch picks on the **positional** argument types only. Keyword arguments and `**` splats flow through dispatch
into the picked method's signature, where they bind via the regular
kwargs rules (§11).

```
fn paint(s: String, *, color = "red")  { "{color} {s}" }
fn paint(n: Long,   *, color = "blue") { "{color} {n}" }

paint("circle")              # → "red circle"     (String)
paint(7)                     # → "blue 7"         (Long)
paint("box", color: "green") # → "green box"
paint(7, **{color: "gold"})  # → "gold 7"
```

Each method's own kw-only defaults, `**rest` catch-all, and parameter
names are independent — only the positional signature participates in
dispatch.

### Method multidispatch (instance methods)

A class may declare several instance methods with the **same name but
different positional-param-type signatures**. They merge into one
dispatcher; `obj.method(args)` then picks the overload on the runtime
types of the explicit arguments. The receiver is fixed by the property
lookup — only the arguments are scored — and `self` is bound into the
picked overload:

```culebra
class Calc {
  new() {}
  go(x: Long) {
    "long: {x}"
  }
  go(x: String) {
    "string: {x}"
  }
  go(x: Long, y: Long) {
    "sum: {x + y}"
  }
}
let c = Calc.new()
c.go(1)     # → "long: 1"
c.go("a")   # → "string: a"
c.go(2, 3)  # → "sum: 5"
```

The same scoring, default-param, `*args`, kwarg, and `**rest` rules as
free-function multimethods apply (a keyword argument flows into the
picked overload). A call with no matching overload raises a catchable
`DispatchError`, exactly like a free-function multimethod.

A class declaring a name **once** keeps a plain method (no dispatcher,
no overhead). The following stay compile-time errors: two methods with
an identical signature, a field and a method sharing a name, and a
duplicate field. Constructors (`new`) and operator/dunder methods
(`__add__`, `__eq__`, `__call__`, …) overload too (see below).

### Method multidispatch (static methods)

Static methods overload the same way. Same-named `static` methods with
different positional-param-type signatures merge into one dispatcher on
the class object; `Cls.method(args)` picks on the argument types. No
`self` participates — a static call binds none:

```culebra
class Vec {
  static make(x: Long) {
    "long: {x}"
  }
  static make(x: String) {
    "str: {x}"
  }
  static make(x: Long, y: Long) {
    "pair: {x}, {y}"
  }
}
Vec.make(5)     # → "long: 5"
Vec.make("hi")  # → "str: hi"
Vec.make(1, 2)  # → "pair: 1, 2"
```

Static and instance overload sets are independent: a static and an
instance method may share a name, each with its own overloads. Two
static methods with an identical signature, and a static field clashing
with a static method name, stay compile-time errors.

### Constructor multidispatch (`new`)

A class may declare several `new` bodies with different
positional-param-type signatures. `C(args)` (or `C.new(args)`) dispatches
on the runtime types of the arguments, exactly like method overloads:

```culebra
class Point {
  new(x: Long, y: Long) {
    self.tag = "xy"
    self.x = x
    self.y = y
  }
  new(s: String) {
    self.tag = "str"
    self.x = s.size()
    self.y = 0
  }
  new() {
    self.tag = "empty"
    self.x = -1
    self.y = -1
  }
}
Point(3, 4).tag  # → "xy"
Point("hi").tag  # → "str"
Point().tag      # → "empty"
```

The overload is picked **before any instance is allocated**, so a call
matching no overload raises a catchable `DispatchError` with no side
effects — no instance is built and no field initializer (§10) runs. When
an overload is picked, its declared field initializers run once, then its
body, with `self` immutable throughout (a `self = …` reassignment raises
`ImmutableError` in every overload, as for a single `new`).

Default parameters, keyword arguments, and `*args` follow the same rules
as method overloads. A class declaring `new` **once** keeps a plain
constructor (no dispatcher, no overhead); two `new` bodies with an
identical signature stay a compile-time error.

### Dunder / operator multidispatch

Operator methods (`__add__`, `__eq__`, `__lt__`, `__index__`, `__call__`,
…, §10) are ordinary instance methods reached through the operator-lookup
path, so several with distinct operand-type signatures merge into one
dispatcher; the operator then picks the overload on the operand's runtime
type:

```culebra
class Vec {
  new(x: Long, y: Long) {
    self.x = x
    self.y = y
  }
  __add__(o: Vec) {
    Vec(self.x + o.x, self.y + o.y)
  }  # elementwise
  __add__(n: Long) {
    Vec(self.x + n, self.y + n)
  }  # scalar
}
let v = Vec(1, 2)
v + Vec(10, 20)  # → Vec(11, 22)   (Vec overload)
v + 5            # → Vec(6, 7)     (Long overload)
```

Commutative auto-reflection is unaffected: `5 + v` still reflects to
`v.__add__(5)` and picks the `Long` overload. An operand matching no
overload raises a catchable `DispatchError` (kind, message, and position
agree across backends) — the same rule as a method with a typed parameter
that the operand doesn't satisfy. A class declaring a dunder **once** keeps
a plain method; two dunder bodies with an identical signature stay a
compile-time error.

---

## 21. Decorators

A `@expr` line before a `fn` or `class` declaration wraps the
declared value through `expr` before binding it to the original name.
Stacked decorators apply bottom-up — the one closest to the
declaration runs first, the topmost runs last:

```culebra
# doctest: skip
@a
@b
fn foo() { ... }
```

is sugar for `foo = a(b(<original fn value>))`.
As in that call, the decorator expressions themselves evaluate top-down
— `a`, then `b` — before either is applied.

### Decorator expression

Each `@` is followed by any expression of the form `name`,
`name.attr`, or `name(args)` — i.e. a `CALL` chain. The expression
is evaluated **once** at declaration time in the enclosing scope;
its result must be callable (a function or a class with a single
positional parameter). Multi-arg factories — `@combine(a, b)` — work
by returning a one-argument decorator from the factory call.

### Bindings

The decorator receives the **unbound** declared value and returns
the value that ends up in the variable:

```culebra
let tag = fn (f) {
  fn () {
    "[{f()}]"
  }
}

@tag
fn greet() {
  "hello"
}

greet()  # "[hello]"
```

For a class, the decorator gets the class object and returns the
object the variable will hold:

```culebra
let mark = fn (cls) {
  cls.marked = true
  cls
}

@mark
class Point {
  new(x, y) {
    self.x = x
    self.y = y
  }
}

Point.marked  # true
```

The name is bound once the decorators have returned. Code that reads it
while one of them runs (a method of the class the decorator calls, a
decorated function calling itself) gets `NameError: undefined variable`.

### Interaction with multimethods

A decorated `fn name(...)` does **not** participate in multimethod
dispatch — the decorator's return value binds directly to `name`.
Combine the patterns by writing the multimethod first and then a
separate decorated wrapper if you need both.

### Built-in decorator: `@value`

`@value` is not a callable — it marks a class as a **value type**. The
reason to reach for it is cost. A small data class used in a hot loop pays
an allocation for every intermediate result it produces; a `@value` class
whose fields are all scalars pays none, because the loop compiles to
machine slots and builds no instance at all:

```culebra
@value
class Vec2 {
  x: Float
  y: Float

  new(x: Long | Float, y: Long | Float) {
    self.x = to_float(x)
    self.y = to_float(y)
  }

  __add__(o) {
    Vec2.new(self.x + o.x, self.y + o.y)
  }

  __mul__(s) {
    Vec2.new(self.x * s, self.y * s)
  }
}

let DT = 1.0 / 60.0
let G = Vec2.new(0, -9.8)

let mut p = Vec2.new(0, 100)
let mut v = Vec2.new(12, 0)

for _ in 0..600 {
  v += G * DT
  p += v * DT
}

inspect(Math.round(p.x))   # => 120
```

Delete the `@value` line and the loop prints the same number, but each
iteration now builds and frees four intermediate instances — `G * DT`,
`v + …`, `v * DT`, `p + …` — and reaches `__add__` and `__mul__` through
the ordinary runtime dispatch. With it, `p` and `v` are four machine slots
the loop never leaves. Where those allocations do not matter, an ordinary
class is the right choice: what `@value` gives up to earn the loop is what
the rest of this section describes.

What it gives up is **identity**: two instances holding the same fields are
the same value, and nothing a program can do tells them apart. It is §5's
value/reference split, applied to a class — an instance becomes what a
`Long` already is, its contents and nothing else, and a value the program
cannot tell apart from a copy is one the compiler may keep in registers,
take apart, and rebuild. An ordinary instance has an identity, so two names
for it are two handles on one mutable thing:

```culebra
class Mutable {
  x: Float
  new(x: Float) { self.x = x }
}

let p = Mutable.new(1.0)
let q = p
q.x = 5.0
inspect(p.x)   # => 5.0
```

The same program over a `@value` class does not get that far. The write is
refused, which is what leaves two names for one value nothing to disagree
about:

```culebra
@value
class Frozen {
  x: Float
  new(x: Float) { self.x = x }
}

let p = Frozen.new(1.0)
let q = p
inspect(p == Frozen.new(1.0))   # => true
q.x = 5.0                       # !! immutable property 'x'
```

The contract has five clauses, each closing one way a program could
observe an instance's identity:

| Clause | Checked |
|---|---|
| Every instance field is declared, and its type is `Long`, `Float`, `Bool`, or another `@value` class (a type parameter of the class reads as its bound, so `x: T` for a `T: Float` is a `Float`) | At the declaration (`SyntaxError`), and at each write in `new` (`TypeError`, §10) |
| No member writes a field the class does not declare — two instances of one value class cannot differ in shape | At the declaration (`SyntaxError`), and while `new` runs (`ImmutableError`) |
| No `__drop__` method or field — a destructor observes *which* instance died | At the declaration (`SyntaxError`) |
| Not also `@packable` — a packed instance aliases shared bytes | At the declaration (`SyntaxError`) |
| Frozen once `new` returns: no field written, added, or removed | At the write (`ImmutableError`) |

Inside `new` the instance is an ordinary object, so a constructor assigns
its declared fields the usual way. What it cannot do is add one:

```culebra
# doctest: skip
@value
class Bad {
  x: Float
  new(k: String) {
    self.x = 1.0
    self.z = 2.0    # SyntaxError at the declaration: `self.z` writes a field
                    # the class does not declare
    self[k] = 2.0   # ImmutableError while `new` runs — the declaration cannot
                    # see a computed key, so the instance refuses it instead
  }
}
```

The freeze closes the rest of the shape, not just the write above:

```culebra
# doctest: skip
v.z = 9          # ImmutableError: cannot add property 'z' to a @value instance
v.remove('x')    # ImmutableError: cannot remove property 'x' from a @value instance
```

A `@value` class gets `eq` and `hash` derived from its fields — the same
pair `@derive(Eq, Hash)` generates — so it is a key matched by its fields
and `==` compares it by structure. Its fields are declared scalars, each
of one type, so the two never part the way they can for a derived class
holding `1` beside `1.0`. They part only for a `Float` field holding
`NaN`: two such instances are one `Set` member and one Object key, while
`==` is false. `hash` is the half an ordinary class does not have: without it an
instance is unhashable, so it cannot be a `Set` member or an Object key at
all. A class that writes its own `__eq__` or `eq` keeps it and opts out of
both, which is what keeps the pair consistent.

Nothing else about the class changes: methods, operators, getters,
statics, `match` type patterns, `keys()` and display all behave as they do
for any class (§10). The field types are deliberately narrow — `String`,
`Array`, `Object` and closures carry a body or an identity of their own —
and a field type naming another `@value` class must name one declared
earlier, or one of the stdlib's (`Vector2`, `Vector3`) where the file
declares nothing of that name. The annotation is a name, so every class the
file declares under that name has to be a `@value` class: one ordinary class
of it, anywhere in the file, and the field is refused.

The unboxed form is decided per binding and is all-or-nothing: one use that
is not a field read, a same-class operand or a reassignment — passing `v`
to an untyped function, storing it in an array — puts that binding on the
ordinary path for its whole scope.

An instance crosses an isolate boundary as a value: it arrives frozen and
equal to the one that was sent ([stdlib §12](stdlib.md#12-isolate)).

### Built-in decorator: `@packable`

`@packable` is not a callable — it marks a class as a **fixed-layout
struct**. Its fields carry a scalar type annotation with an optional
default (`x: Float32 = 0.0`), and the decorator fixes their byte layout
(C-ABI alignment). Packable classes back `SharedBuffer`, the zero-copy
buffer shared across isolates — see
[stdlib §12 SharedBuffer](stdlib.md#sharedbuffer--zero-copy-shared-fixed-layout-data).

### Why `@` doesn't collide with the matmul operator

`@` is also the binary matrix-multiplication operator (PEP 465).
The two uses never overlap: decorator `@` only matches at statement
prefix position, while matmul `@` is parsed inside an expression
between two operands and never crosses a newline. So
`}\n@deco fn ...` is unambiguously two statements (a decorator on a
fresh declaration), not a matmul continuation of the preceding
expression.

The field shorthand `@name` (`self.name`) adds no third case. It is
an operand, so it starts an expression or a statement, and a binary
operator never continues from a line break. After an operand on the
same line, `a @b` and `a @ b` are both matmul: `@name` is read as a
field only where an operand is due.

---

## 22. Command-line interface

    culebra [flags] [script.cul | -] [arg ...]
    culebra <command> [command-flags]

Everything after the script path is captured verbatim and exposed to the
script as `Sys.argv` — no `--` needed; see
[`docs/stdlib.md`](stdlib.md). A standalone `--` before the script is an
optional escape hatch: it stops flag parsing, so the next argument is taken
as the script even if it begins with a dash.

`-` reads the script from stdin instead of a file, e.g.
`curl ... | culebra -`. `Sys.script` is `nil` there, same as in the REPL; a
file actually named `-` is still reachable by spelling the path, e.g. `./-`.

### Flags

| Flag           | Effect                                                    |
|----------------|-----------------------------------------------------------|
| `--shell`      | Start the REPL (the default when no script is given).     |
| `--ast`        | Print the parsed AST instead of running it, without the checks a run makes before it starts (a name nothing defines is no error), so the dump is the same in every build: one without a window has no `Scene`. |
| `--debug`      | Print debug diagnostics while running.                    |
| `--record-io=<file>` | As the run ends, write to `<file>` what it read and wrote, as a build tool learns a step's inputs and outputs from the step itself (a compiler's `-MD`): a JSON object of four sorted arrays of absolute paths, each with its directory's symlinks resolved and its own name kept. `modules`: the entry and every module it imported. `read`: files whose content was asked for, there or not, since one that appears later would change the run (`FS.read`, `FS.copy`'s source, `File.open` to read, `Dir.embedded` and `Dir.disk` run from source, `Dir.zip`, `Env.load`, `Tensor.from_csv`, `Search.load`, `Llama.load`, `view.font`, a `Sqlite` database, an `Http` file part). `probed`: paths only looked at, not read (existence, kind, size, `FS.stat`, a listing, `FS.watch`; `FS.walk` and `FS.glob` by the directory they start in). `wrote`: paths written, created, removed or renamed (`FS.mkdtemp`'s directory, an `Http` request's `into:` file, a `Sqlite` database too). The record says what was touched, whatever the order: a file written and read back is in both `wrote` and `read`, and which paths are a step's inputs (as make takes them, all but its outputs) is for the build tool to say. A `Sqlite` database in memory is no file. Every isolate's are included; a child process's (`Proc.run`) are not. Written even when the program ends with an error or `Sys.exit`; a file that cannot be written stops the run before it starts. |
| `--jit`        | Use the LLVM ORC JIT instead of the bytecode VM. |
| `--jit-faststart` | Like `--jit`, but skips both the IR and the machine-code optimizers, cutting JIT warmup time 3–5x. The steady-state cost tracks how much of the hot work the optimizer can reach: ~0% when it is in the C++/BLAS runtime, ~30% on call-heavy script code, several-fold on tight scalar arithmetic. Implies `-O0`. Output matches `--jit`. |
| `--emit-llvm`  | With `--jit`, print the generated IR and exit.            |
| `-O0`..`-O3`   | With `--jit`, select the LLVM optimization level. Default `-O2`. |
| `-h`, `--help` | Print the option / command summary and exit.              |
| `--version`    | Print the version, the commit a development build came from, and the available backends, then exit. A build of a release tag with a clean checkout prints the bare version. |

### Keeping what `--jit` compiled: `CULEBRA_JIT_CACHE`

`--jit` compiles every function of the program before it starts, so a
large program takes a while to begin. The compiled code is kept on disk,
and a later run of the same program loads it instead:

```bash
culebra --jit prog.cul      # compiles, and keeps the code
culebra --jit prog.cul      # loads it: the start is much shorter
```

`CULEBRA_JIT_CACHE` in the environment says where, or turns it off:

| Value | Where the code is kept |
|---|---|
| unset, `auto`, `on`, `1` | In `culebra/jit` under the user's cache directory: `$XDG_CACHE_HOME` or `~/.cache` on Linux, `~/Library/Caches` on macOS, `%LOCALAPPDATA%` on Windows. |
| `off`, `0`, empty | Nowhere: every run compiles. |
| anything else | In the directory of that name, created if need be. |

The first run is not made shorter, and neither is one after the program,
an imported module, the options or the `culebra` binary changed: that run
compiles again, so the cache never has to be cleared by hand. What the
program does and prints is the same either way. Code unused for five days
is deleted, and the directory is kept under 512 MB
(`CULEBRA_JIT_CACHE_MAX_MB` sets another limit), the code unused the
longest going first. It can be deleted at any time.

The code in it is run as it is. The default directory is used only if it
belongs to the user running `culebra` (under `sudo` it may not, and then
nothing is kept) and is closed to other writers; if you name one, name one
that only you can write to. A program that embeds Culebra keeps nothing
unless `CULEBRA_JIT_CACHE` is set.

### Subcommands

The binary carries the toolchain as well. The development subcommands
are documented in [`tooling.md`](tooling.md) and the packaging ones in
[`deployment.md`](deployment.md).

| Command | Effect | Reference |
|---|---|---|
| `test [paths...]` | Run tests and doctests (`--filter`, `--doc`, `--reporter`, `--bail`, `--list`). | [`tooling.md` §1](tooling.md#1-testing-culebra-test) |
| `lint [paths...]` | Report static errors and warnings without running (`--fix` removes unused imports). | [`tooling.md` §2](tooling.md#2-linting-culebra-lint) |
| `fmt [paths...]` | Reformat source to the canonical style (`-i` in place, `-l` list, `--check`). | [`tooling.md` §3](tooling.md#3-formatting-culebra-fmt) |
| `dap` | Speak the Debug Adapter Protocol over stdin/stdout; an editor launches it. | [`tooling.md` §4](tooling.md#4-debugging-culebra-dap) |
| `build <in.cul> -o <out>` | Compile ahead-of-time into a standalone executable (§24 covers the module graph it bundles; `culebra build --help` lists the cross-compile flags). | [`deployment.md` §1](deployment.md#1-standalone-binary-build-culebra-build) |
| `wrap` | Build an extended `culebra` binary that exposes your own C++ classes as builtins. | [`deployment.md` §3](deployment.md#3-wrapping-c-libraries-culebra-wrap) |
| `toolchain [status\|install\|uninstall]` | Report, install or remove what `build` needs to link on this host. | [`deployment.md` §1](deployment.md#1-standalone-binary-build-culebra-build) |


If no script is provided, the REPL is launched automatically. It
always runs on the VM's executor — a prompt line is never a hot loop,
so `--jit` applies to scripts only and passing it here just prints a
note. Session state is preserved across inputs: `let`, `mut`, and
`fn` declarations from one input are visible to subsequent inputs,
including from inside nested closures.

Each accepted input's result is echoed, except when it is `nil` —
`println(...)`, a `fn` declaration and an `if` without an else branch
all evaluate to nil, and echoing it would double every line of output.
Output written by the program itself (`println`, `print`) is unaffected.

The REPL persists input history across sessions. The path is
`$CULEBRA_HISTFILE` if set, otherwise `$XDG_STATE_HOME/culebra/history`
when defined, otherwise `~/.culebra_history`. History is rewritten
after each accepted line so a crash mid-session doesn't lose it.

### CLI-installed globals

The CLI binary adds three globals to the script environment before
running user code:

| Global    | Aliased to    |
|-----------|---------------|
| `inspect` | `IO.inspect`  |
| `print`   | `IO.print`    |
| `println` | `IO.println`  |

These are convenience shortcuts for the most common output calls;
they point to the same function values that live under `IO`, so
`inspect(x)` and `IO.inspect(x)` are fully equivalent. Both engines bind
them unconditionally, so a program embedded in a C++ host sees the same
three names a script does.

---

## 23. Known limitations

* No big integers or bignums; `Long` overflow wraps.
* Single-quoted `'...'` strings are raw (no escapes, no interpolation,
  no embedded apostrophes). Double-quoted `"..."` strings recognize a
  fixed escape set (`\n \r \t \\ \" \{`, plus `\xHH`, `\uXXXX` and
  `\UXXXXXXXX`, §2); the `{{` / `}}` form for literal braces is not
  supported.
* `String` is byte-indexed (`size` / `slice` count bytes); Unicode
  work goes through `code_points()` / `graphemes()` iterators.
* `Array` / `Object` / `Tuple` / `Set` equality is structural (by value);
  only `Function` / `Tensor` compare by reference identity.
* Type annotations are enforced only at function boundaries, annotated
  assignments and writes to a class's declared fields (§10, §14); they
  do not make the language static.
* Pattern matching has no exhaustiveness check.
* Dot-form property names are identifiers only (`obj.foo`). Non-String
  hashable keys (`Long`, `Float`, `Bool`, `Nil`, `Tuple`, enum variants)
  reach the Object via the subscript path (`obj[k]`) and live in a
  sidecar map.
  Runtime `String` keys via `obj[k]` unify with the shape — `obj['x']`
  and `obj.x` reach the same slot. See §10 "Subscript assignment".
* `yield` belongs in the body of a function or a method; at the top level
  of a file, in a `|...|` lambda, in `new` and in `__drop__` it is a
  parse-time `SyntaxError` (§11 "Generators").

---

## 24. Modules

A program may span multiple files. One file `imports` another by
name; the imported file may `export` selected bindings to expose
them to importers. The system is static and minimal — paths are
literal strings, imports and exports appear only at the top level,
and the runtime never resolves a name across files at call time.

### Module syntax

A module's source is an ordinary culebra file. It exposes bindings
through one or more `export` statements:

    # math_utils.cul
    let add = fn (a, b) { a + b }
    let sub = fn (a, b) { a - b }
    let helper = fn () { ... }      # internal, not exported

    class Pair {
      new (x, y) { self.x = x; self.y = y }
    }

    export { add, sub, Pair }

A consumer of the module imports it through a single name:

    # main.cul
    import math from './math_utils.cul'

    math.add(2, 3)            # 5
    let p = math.Pair.new(1, 2)
    math.helper               # nil — not on the export Object

### Statements

| Form | Meaning |
|---|---|
| `import NAME from 'path'` | Loads the module at `path` and binds its export Object under `NAME` in the current file. |
| `export { N1, N2, ... }` | Adds each listed local name to the exporting module's export Object. |

The path is a STRING literal (single-quoted, non-interpolated). It
is resolved relative to the importing module's directory. Absolute
paths are accepted unchanged.

### Top-level only

Both `import` and `export` may only appear as top-level statements
of a module. They are syntactically rejected inside functions,
`if` branches, blocks, and so on:

    let f = fn () {
      import lib from './lib.cul'    # SyntaxError
    }

This rule guarantees that the dependency graph and the set of
exported names are determined at parse time, which is required
for both bundled AOT builds and tree-shaking analysis.

### Evaluation rules

1. **Dependency resolution.** The driver loads the entry module,
   walks its `import` statements to find dependencies, recurses,
   and records absolute paths in load order. The resulting graph
   is topologically sorted (every module appears after its
   dependencies), except where two modules import each other: see
   "Circular imports" below.
2. **Per-module scope.** Each dependency is evaluated in its own
   fresh scope. Top-level bindings inside the module are visible
   only within that file plus its export Object — they do not
   leak into the importer.
3. **Caching.** The same absolute path is evaluated at most once
   per program; subsequent imports retrieve the cached export
   Object.
4. **Export Object.** After a dependency's body finishes, the
   runtime collects every name listed in its `EXPORT_STMT`s into
   a single Object, which is **frozen**: no property is written,
   added, or removed, through the import's name or any alias of it
   (`ImmutableError`). Multiple `export` statements are **merged**
   in source order — a file may issue `export` more than once.
5. **Entry module.** The entry module evaluates last and shares
   the caller-facing scope, so its top-level bindings remain
   visible to whoever invoked the program.

### Exports

* A module without any `export` statement produces an empty
  Object. `import x from '...'` still succeeds; missing members
  read back as `nil` per the standard Object property rule
  (§10). Useful for side-effect-only modules.
* Multiple `export { ... }` statements in a single file are
  merged. This lets a file declare a few helpers, export them,
  declare more, export more.
* Listing the same name twice — whether in one `EXPORT_STMT` or
  spread across multiple — is a `SyntaxError` (parse-time). The
  name must be defined as a local binding in the module before the
  export references it.

### A module's members

A read of `mod.name`, where `name` is one the module exports, is a
read of that member, made once where the module is imported: the
export Object is frozen, so the value at the import is the value at
every later read. A function that reads `mod.name` closes over that
member, not over the module. What it carries is the member and what
the member itself reads, never the module's other members or the
state they keep:

    # cache.cul
    mut memo = nil
    let load = fn () { memo = memo ?? read_all(); memo }
    let parse = fn (line) { line.split(',') }
    export { load, parse }

    # main.cul
    import cache from './cache.cul'
    Parallel.map(lines, |l| cache.parse(l))   # sends `parse` alone
    Parallel.map(lines, |l| cache.load())     # SendError: `load` holds `memo`

An isolate tells the two apart (docs/stdlib.md, "Sendable"): a `mut`
the module keeps is not Sendable, and a function that reads the module
as a whole (`let m = mod`, `{...mod}`, `mod.keys()`, `mod?.f`) still
carries all of it. So does identity: a member that reads `self` is one
bound method for the whole program, `mod.f == mod.f` where `o.f == o.f`
is `false` (§10); it reads the export Object as its `self`, whether
called as `mod.f()` or read first (`let f = mod.f; f()`). The freeze is
shallow, as a `@value` instance's is: a member that holds an Array or an
Object can still change what it holds (`mod.items.push(x)`).

### Circular imports

Two modules may import each other, directly or through others, when
what each reads of the other is read inside functions that run once
both are loaded. The module reached first through the imports runs
second: when `even.cul` imports `odd.cul`, which imports `even.cul`
back, `odd.cul` runs first, while `even.cul` has bound none of its
names. Its import still binds `even`, to `even.cul`'s export Object,
which gains each name `even.cul` exports as soon as the top-level
statement that declares it has run, and is frozen with the final
values when `even.cul` ends:

    # even.cul
    import odd from './odd.cul'
    fn is_even(n) { n == 0 ? true : odd.is_odd(n - 1) }
    println(is_even(4))     # true: is_even is there by now
    export { is_even }

    # odd.cul
    import even from './even.cul'
    fn is_odd(n) { n == 0 ? false : even.is_even(n - 1) }
    export { is_odd }

Reading a member the other module exports before it has declared it
(at `odd.cul`'s top level, say) is an `ImportError` at the read, naming
the member and the module: `circular import: 'is_even' is read from
'/path/even.cul' before that module defines it`. A destructuring
import, `let { is_even } = even` at the top level, reads the members at
once and so fails the same way; inside a function it is fine. A name
the module does not export reads as `nil`, as on any module, and the
Object refuses a write from another module while it loads as it does
once frozen.

### Errors

| Trigger | `kind` |
|---|---|
| `import` from a file that doesn't exist | `IOError` |
| Imported file fails to parse | `SyntaxError` |
| In a circular import, a member read before its module declares it | `ImportError` |
| `import` or `export` outside top level | `SyntaxError` |
| Duplicate name in one `export` statement | `SyntaxError` |
| `export { foo }` but `foo` is not defined in the module | `NameError` |
| Writing, adding or removing a property of an export Object | `ImmutableError` |

(Missing-member lookup on an imported namespace is *not* an
error — `mod.unknown` returns `nil`, matching the rule for
plain Objects in §10.)

Both backends surface these errors identically. Module resolution
(a missing file, a file that does not parse) is reported while the
program loads, before any code runs, and without a `line` / `col`.
Imports are top-level only, so no `try` can wrap one: those two errors
cannot be caught. The `ImportError` of a circular import is raised at
the read, with its position, and a `try` around the read catches it; it
is listed with the other kinds in §15.

### Backend equivalence

Both engines produce identical observable behavior for any
module program, and both wire dependencies the same way: every
module's body compiles into one scope-isolated program. After each
dependency's body, the compiled code calls
`culebra_runtime_module_register` with the absolute path and the
export Object, which it freezes; `IMPORT_STMT` compiles to
`culebra_runtime_module_get` with the same path and binds the result,
and each member the importer reads (above) to that member of it.

The module table is a `thread_local` keyed by absolute path, so
the same module compiled into different JIT sessions on the
same thread observes the same caching rules without sharing
state between threads.

---

## 25. Appendix: VM ↔ JIT divergence

This document is normative. The VM's executor and the LLVM lowering
consume the same bytecode from the same compiler and are required to
produce **identical observable behavior** for every program — same
return values, same side-effect ordering, same error `kind` / `message`
/ location. Internal representation is free to differ as long as the
externally observable behavior matches; any deviation in observable
behavior is a bug. A released binary is the independent second
implementation the checks compare against.

### Identical observable behavior

The following are guaranteed identical across VM, JIT, and AOT
builds:

* **Numerics (§7).** Long overflow wrap, Float IEEE-754 (NaN, inf,
  signed zero), division/modulo by zero raising
  `ZeroDivisionError`, comparison and truthiness rules.
* **Argument evaluation order.** Left-to-right in source order for
  positional, keyword, and `**`-splat arguments, with `||` / `&&` /
  `??` short-circuiting at the first decisive operand. The same
  rule applies to array and object literals.
* **Method dispatch and UFCS (§10), operator special methods (§10),
  `__str__` display (§10), and the iterator protocol (§18.5).**
* **`throw` / `try` / `catch` / `defer` (§15).** Including
  function-level and top-level `defer` firing on the throw-unwind
  path. The JIT lowers throws to LLVM `invoke` / `landingpad` with
  the Itanium personality; observable propagation is identical.
* **Auto-drop (§17).** Fires on every refcount-to-zero transition,
  whether triggered by scope exit, property overwrite, or array
  rebind. Cascade order — parent before child — is the same.
  Scope-owned cycle members drop at their scope's exit on both
  backends; closure-held and top-level cycles fire at the GC backstop
  (collection-timed, order unspecified — see §17).
* **Error reporting.** Every `kind` listed in §15 fires under the
  same trigger condition on both backends; `e.message`, `e.line`,
  `e.col` and `e.trace` are populated identically. Uncaught errors print
  the same report. An AOT build has no source line in it, and a trace only
  with `--error-trace` (§15).
* **Class sugar (§10), `static` methods, immutable `self`, and the
  auto-synthesized `parameters()` reflection.**
* **Module-scope evaluation.** Statement order, top-level closures,
  forward-reference resolution, and decorator application all
  follow the same rules.

### Permitted internal optimizations

These change how the program executes but not what it observes:

* **Object property storage.** Both engines share a process-interned
  hidden-class (Shape) layout with vector-backed slots; the JIT adds
  per-callsite inline caches. Iteration order over an Object's keys
  is insertion order on both.
* **HOF inlining.** Under `--jit`, `array.map / filter / for_each /
  reduce` and `range(N).<HOF>(...)` / `iter.map(λ).collect()` compile
  their lambda bodies directly into the iteration loop. Side-effect
  order is preserved.
* **Class method storage.** Methods live on a shared per-class meta
  object reached via prototype delegation. `obj.m` returns a bound
  function on either engine.
* **Cycle-collector scheduling.** Both engines share one full,
  non-generational mark-sweep on an adaptive threshold (re-armed
  from the surviving live set and live bytes), so the collect
  *timing* differs between runs. What a program observes does not:
  cycle members still fire `__drop__` in the pre-sweep pass (§17).
* **Forward-reference pre-allocation.** Both engines scan each
  function body and pre-allocate capture cells, so closures compiled
  before their `let` declaration still see the post-declaration
  value.

### Technical differences without behavioral impact

These do not affect any program-visible behavior, but operators
embedding Culebra should be aware:

* **Cycle collector internals.** Both engines share one conservative
  stack-scanning mark-sweep. It reclaims every cycle shape —
  including one routed purely through `Object` property maps.
* **Thread safety.** Most runtime state — the garbage collector,
  the defer stack, the interrupt flag — lives in
  a `thread_local` `Runtime`, so concurrent isolates on separate
  threads do not share it. The two process-global intern tables, the
  `ShapeRegistry` and the trait registry, are mutex-guarded; a Shape
  that already exists is found without taking the lock.
  Execution within a single `Runtime` is
  single-threaded: an embedder that drives one `Runtime` from
  multiple threads must serialize the calls itself.

### Top-level drop note (§17)

Top-level bindings to `__drop__`-bearing objects live until program exit
without running `__drop__`, on either engine (see §17 for the worked
example): the engines suppress drop at the top-level scope release.
Use `defer` or a factory function for script-wide resources
regardless of which lane you run on.

When in doubt, this document is authoritative — a deviation in
observable behavior on any lane is treated as a bug, and the two
lanes plus the released-binary differential are what detect it.
