Culebra Quick Guide
====================

One file with what cannot be looked up: the syntax, the habits from
other languages that do *not* carry over, and the signatures of the
library a program reaches for without being told to. The reference set
it condenses ([`handbook.md`](handbook.md),
[`language.md`](language.md), [`stdlib.md`](stdlib.md)) is around 150k
tokens; this is the part that fits in a prompt.

Every ` ```culebra ` block below is executed by `culebra test --doc
docs`, so it cannot drift from the implementation. A line ending in
`# => <value>` is verified stdout; `# !! <pattern>` is a verified
throw.

Contents
--------

1. [Running a program](#1-running-a-program)
2. [Syntax](#2-syntax)
3. [What does not carry over](#3-what-does-not-carry-over)
4. [Signature index](#4-signature-index)
5. [Templates](#5-templates)

## 1. Running a program

```bash
culebra prog.cul                 # the bytecode VM (default)
culebra --jit prog.cul           # LLVM ORC JIT — identical output
culebra build prog.cul -o prog   # AOT, self-contained binary
culebra test                     # run every test_*.cul below the cwd
culebra fmt -i .                 # format in place (no style options)
culebra lint .                   # static checks; exit 1 warn, 2 error
culebra docs -g 'Math.wrap'      # look a signature up in the reference
culebra docs stdlib Scene        # print one namespace's chapter whole
```

Source files use the `.cul` extension. There is no project file, no
manifest, and no package manager: the whole standard library is in
scope without an `import`.

Undefined names are rejected before the program runs, so a wrong
library guess fails immediately rather than halfway through:

```culebra
# !! undefined variable 'puts'
puts('hi')
```

`lint` flags a member the text shows is missing (`Math.abss(1)`), not
one on a value it cannot see (`xs.len()` on a parameter): that fails when
the line runs, and a missing property is `nil`. So run what you write.

The reference is inside the binary and matches the build being run.
`culebra docs -g <pattern>` prints the sections that match and exits 1
when none do, which settles whether an API exists. Patterns are
identifiers or phrases, not questions.

## 2. Syntax

### 2.1 Bindings

Bindings are immutable unless declared `mut`. A bare `x = ...`
introduces a binding, or reassigns the nearest enclosing one.

```culebra
x = 1       # immutable binding, or reassign an outer one
let y = 2   # immutable
mut z = 3   # mutable
z = 4       # bare reassignment
z += 1      # also -= *= /= %= **= @= &= |= ^= <<= >>= >>>=
inspect(z)  # => 5
```

Parameters are immutable too — assigning to one is an error, not a
local copy:

```culebra
bump = fn (n) {
  n += 1
  n
}
inspect(try {
  bump(1)
} catch e {
  e.kind
})  # => 'ImmutableError'
```

Introducing a binding that would shadow a *captured outer* variable is
a compile-time error. Block-local rebinding inside one function is
fine.

### 2.2 Types

```culebra
inspect(type_of(nil))     # => 'Nil'
inspect(type_of(true))    # => 'Bool'
inspect(type_of(42))      # => 'Long'
inspect(type_of(3.14))    # => 'Float'
inspect(type_of('hi'))    # => 'String'
inspect(type_of([1, 2]))  # => 'Array'
inspect(type_of({a: 1}))  # => 'Object'
inspect(type_of(fn () {
  1
}))                                    # => 'Function'
inspect(type_of((1, 'a')))             # => 'Tuple'
inspect(type_of(Set(1, 2)))            # => 'Set'
inspect(type_of('hello'.slice(1, 3)))  # => 'StringView'
inspect(type_of(0..3))                 # => 'Range'
```

`Tensor` is the thirteenth (section 4). `Object` is the substrate for
classes, modules and errors. A number literal may hold `_` between
digits: `1_000_000`, `0xFF_FF`, `3.141_592`.

### 2.3 Control flow

`if`, `match` and `cond` are expressions; `while` and `for` are
statements.

```culebra
n = 7
sign = if n > 0 {
  1
} else if n < 0 {
  -1
} else {
  0
}
inspect(sign)  # => 1

label = match n {
  0 => 'zero',
  k if k < 10 => 'small',
  _ => 'large',
}
inspect(label)  # => 'small'

grade = cond {
  # a subjectless match
  n >= 90 => 'A',
  n >= 5 => 'B',
  _ => 'C',
}
inspect(grade)                    # => 'B'
inspect(n > 5 ? 'big' : 'small')  # => 'big'
```

```culebra
for i in 0..3 {
  inspect(i)
}  # exclusive; 0..=2 inclusive; `by k` steps
# => |
# 0
# 1
# 2

for k, v in {a: 1, b: 2} {
  inspect("{k}={v}")
}
# => |
# 'a=1'
# 'b=2'
```

`break` and `continue` work in both loops. Either loop may carry a
label, and `break` / `continue` may name one to leave (or advance) that
loop instead of the innermost — the label goes on the same line as the
keyword, and names no variable. A `nobreak` block runs only if the loop
was not broken out of. `while`, `if` and `match` accept an init clause
scoped to the construct:

```culebra
for v in [1, 3, 5] {
  if v % 2 == 0 {
    break
  }
} nobreak {
  inspect('all odd')  # => 'all odd'
}

while mut i = 0; i < 3 {
  i += 1
}
if let m = 6; m > 5 {
  inspect('big')
}  # => 'big'

search: for row in [[1, 2], [3, 4]] {
  for cell in row {
    if cell == 3 {
      inspect(cell)  # => 3
      break search
    }
  }
}
```

### 2.4 Functions

```culebra
add = fn (a, b) {
  a + b
}
inspect(add(2, 3))  # => 5

typed = fn (a: Long, b: Long) -> Long {
  a + b
}
inspect(typed(2, 3))  # => 5

square = |x| x * x  # a lambda body is a single expression by default
inspect(square(7))  # => 49

inspect([1, 2, 3].map(|x| x * 2))  # => [2, 4, 6]
inspect([[1, 2]].map(fn ((a, b)) {
  a + b
}))  # => [3]
```

Bind a literal like any other value (`name = fn (...) { ... }`), or use
the declaration form `fn name(...) { ... }`. Pass a callback inline as
`|x|`; braces also work — `|x| { ... }` accepts statements, just like
`fn (x) { ... }`.

For a named function — one you are going to call by name, especially a
recursive one — prefer the declaration form. Only it takes part in
[multimethod dispatch](#29-classes-ufcs-multimethods-traits) and only it
gives `fn.name` a source-level name; the two forms are otherwise
interchangeable (a bound literal can be a [generator](#26-iterators)
too). Inside either one a bare `fn` in the body calls the function
itself, but inside a `|x|` lambda in that body it is the lambda:

```culebra
fn fib(x) {
  if x < 2 {
    x
  } else {
    fn(x - 2) + fn(x - 1)
  }
}
inspect(fib(10))   # => 55
inspect(fib.name)  # => 'fib'
```

A block evaluates to its last expression, so `return` is rarely
needed. `*` makes the rest keyword-only, `**rest` collects unknown
keywords, `*rest` collects extra positionals, and a call spreads an
Array into positionals with `f(*xs)`:

```culebra
greet = fn (name, *, greeting = 'hi', **opts) {
  suffix = opts.has('loud') && opts.loud ? '!' : ''
  "{greeting}, {name}{suffix}"
}
inspect(greet('alice'))                     # => 'hi, alice'
inspect(greet('bob', greeting: 'yo'))       # => 'yo, bob'
inspect(greet('cy', loud: true))            # => 'hi, cy!'
inspect(greet('dee', **{greeting: 'hey'}))  # => 'hey, dee'
inspect(greet(*['eve'], greeting: 'yo'))    # => 'yo, eve'
```

### 2.5 Strings

Double quotes interpolate; single quotes are literal.

```culebra
name = 'Culebra'
inspect("hello, {name}")  # => 'hello, Culebra'
inspect('hello, {name}')  # => 'hello, {name}'
inspect('a' + 'b')        # => 'ab'
```

`size()` counts UTF-8 bytes; `for` and `iter()` step one Unicode
scalar; `graphemes()` steps one user-perceived character.

```culebra
inspect('café'.size())                        # => 5
inspect('café'.graphemes().collect().size())  # => 4
inspect('café'.slice(0, 1))                   # => 'c'
inspect('hello world'.split(' '))              # => ['hello', 'world']
inspect(['a', 'b'].join('-'))                  # => 'a-b'
```

`"""` is a block string: it interpolates like `"..."`, strips the
indentation of its closing delimiter, and drops the newline before it.
The closing `"""` must be on its own line. Use it for anything
multi-line rather than concatenating `\n`.

```culebra
sql = """
    SELECT *
    FROM t
    """

inspect(sql.lines())  # => ['SELECT *', 'FROM t']
```

### 2.6 Iterators

`range` is lazy, `iota` allocates. Only an Array's `map` / `filter`
are eager: on a Range, Set, Tuple or iterator they give an Iterator,
and `collect()` (or `to_array()`) makes an Array of any of these.
`.iter()` makes an Array lazy; chains stop at the first consumer and
build no intermediates.

```culebra
inspect(iota(3))  # => [0, 1, 2]
inspect(range(1000).filter(|x| x % 2 == 0).map(|x| x * 3).take(4).collect())
# => [0, 6, 12, 18]
inspect(range(1, 11).reduce(0, |a, x| a + x))                  # => 55
inspect([1, 2, 3, 4].iter().zip(['a', 'b']).collect().size())  # => 2

for i, v in ['x', 'y'].enumerate() {
  inspect("{i}:{v}")
}
# => |
# '0:x'
# '1:y'
```

A function whose body contains `yield` is a generator; calling it
returns an iterator.

```culebra
fn countdown(start) {
  mut i = start
  while i > 0 {
    yield i
    i -= 1
  }
}
inspect(countdown(3).collect())  # => [3, 2, 1]
```

A method that yields makes its object iterable
(`iter() { for x in self.items { yield x } }`). Any object with `iter()`,
`has_next()` and `next()` works with `for` and with every chain method.

### 2.7 Pattern matching

```culebra
describe = fn (v) {
  match v {
    0 => 'zero',
    1 | 2 | 3 => 'small',
    ..0 => 'negative',
    n: Long if n > 100 => "big ({n})",
    n: Long => "int ({n})",
    s: String => "str ({s})",
    [] => 'empty',
    [x] => "one ({x})",
    [head, ...tail] => "head={head} rest={tail.size()}",
    {name} => "named {name}",
    _ => 'other',
  }
}
inspect(describe(2))            # => 'small'
inspect(describe(-2.5))         # => 'negative'
inspect(describe(999))          # => 'big (999)'
inspect(describe([1, 2, 3]))    # => 'head=1 rest=2'
inspect(describe({name: 'z'}))  # => 'named z'
```

A range pattern (`..0`, `1..=9`, `0.5..`) matches any number inside the
interval, `Long` or `Float` — the values `(1..=9).contains(x)` accepts.
There is no exhaustiveness check; supply a `_` arm.

A bare name is read by its first letter: uppercase is a type test that
binds nothing (`String => …`, `Shape.Origin => …`), any other name binds
the value. To compare with a constant, use a guard (`n if n == LIMIT`).

The same patterns bind (`let (a, b) = pair`); without `let` they assign
to *existing* variables, right-hand side evaluated first — `(a, b) =
(b, a)` swaps, `(x, y) = match … { … }` writes both.

### 2.8 Errors, `defer`, `__drop__`

Any value can be thrown, and `try` is an expression.

```culebra
check = fn (x) {
  if x < 0 {
    throw "negative: {x}"
  }
  x
}
inspect(try {
  check(-1)
} catch e {
  e
})  # => 'negative: -1'
```

What follows `catch` is a pattern, as in a `match` arm, and a `try` takes
several clauses: `catch e` takes whatever was thrown, a clause that tests
takes only what it matches, and a value no clause takes keeps propagating.

```culebra
class Timeout {
  new(@after) {}
}
wait = fn (v) {
  try {
    throw v
  } catch t: Timeout if t.after > 10 {
    'slow'
  } catch Timeout {
    'timeout'
  } catch e {
    "other: {e}"
  }
}
inspect(wait(Timeout(30)))  # => 'slow'
inspect(wait(Timeout(1)))   # => 'timeout'
inspect(wait('x'))          # => 'other: x'
```

Built-in errors are Objects carrying a `kind`, and the kind is a type name
that takes an Object carrying it (`catch IOError`, `e: TypeError`):

```culebra
inspect(try {
  1 / 0
} catch e {
  e.kind
})  # => 'ZeroDivisionError'
```

`e.trace` lists the calls that led there, innermost first; an uncaught
error prints them. AOT builds need `--error-trace` (else `nil`).

`defer` runs on every exit path from the enclosing block, in LIFO
order. An Object with a no-arg `__drop__` property has it called when the
last reference goes away.

```culebra
{
  defer {
    inspect('second')
  }
  defer {
    inspect('first')
  }
  inspect('body')
}
# => |
# 'body'
# 'first'
# 'second'
```

```culebra
{
  r = {__drop__: fn () {
    inspect('released')
  }}
  inspect('in scope')
}
inspect('after')
# => |
# 'in scope'
# 'released'
# 'after'
```

### 2.9 Classes, UFCS, multimethods, traits

Fields are reached through `self` (not `this`). Calling the class is
shorthand for `.new`. A class can define `__drop__()` for RAII cleanup,
the same way an object literal does (2.8) — it fires when the last
reference to an instance goes away.

```culebra
class Car {
  wheels = 4  # declared field with a default
  new(@mpr, @wheels?) {  # field parameters: stored into self.mpr / self.wheels
    self.miles = 0
  }
  __drop__() {}  # cleanup resources when the last reference goes away
  run(n) {
    self.miles += self.mpr * n
  }
  get far() {
    self.miles > 10
  }  # computed property, no parentheses
  static unit() {
    Car(1)
  }
}

c = Car(5)
c.run(3)
inspect(c.miles)   # => 15
inspect(c.far)     # => true
inspect(c.wheels)  # => 4
inspect(type_of(c))  # => 'Car'
```

A `new` parameter written `@x` also stores into the field `x`
(declaring it if the body does not); `@x?` is optional and takes the
declaration's default, so `Car(5, wheels: 3)` overrides the 4.

Inside a method, `@name` is `self.name`, in a read, a write or a call
(`@miles += @mpr * n`, `@items.push(x)`). The `@` touches the name, and
a bare `@` is not `self`. Outside a method it raises the `NameError` that
`self` does. `a @ b` (matrix product) and `@deco` before a declaration
keep their meaning. A lambda written in a method keeps that method's
`self` wherever it is called from (an object literal's `f: fn` is that
object's method).

```culebra
class Tally {
  new() {
    @n = 0
  }
  add(k) {
    @n += k
    self
  }
}
inspect(Tally().add(2).add(3).n)  # => 5
```

Operators map to dunder methods (`__add__`, `__eq__`, `__lt__`,
`__index__`, `__setindex__`, `__call__`, ...). When the left operand
has no such method (`2.0 - v`), the right operand's reflected method
(`__rsub__`, `__radd__`, ...) answers.

Any free function `f(x, ...)` can be called as `x.f(...)`, but an
existing property or method always wins, and a first parameter whose
annotation rejects `x` takes `f` out of the running:

```culebra
double = fn (x) {
  x * 2
}
inspect(42.double())  # => 84
```

Several free functions may share a name and dispatch on their declared
parameter types:

```culebra
class Circle {
  new(r) {
    self.r = r
  }
}
fn area(c: Circle) {
  3 * c.r * c.r
}
fn area(n: Long) {
  n
}
inspect(area(Circle(2)))  # => 12
inspect(area(10))         # => 10
```

A `trait` is structural: any class with matching method names and
arities conforms, with no `impl` declaration. Trait methods may carry
a default body, and `@derive(Eq, Hash, Show, Comparable)` generates
the usual conformance methods.

```culebra
trait Greeter {
  hello() -> String
}
class Bob {
  new(n) {
    self.n = n
  }
  hello() {
    "hi, {self.n}"
  }
}
greet = fn (g: Greeter) -> String {
  g.hello()
}
inspect(greet(Bob('Ann')))  # => 'hi, Ann'
```

An `enum` is a sum type: nullary variants are singleton values, payload
variants are constructors, and `match` takes them apart. A variant is
`Eq` and `Hashable` as-is, so it is an Object / Set key.

```culebra
enum Shape {
  Circle(Float),
  Rect(Float, Float),
  Origin,
}
area = fn (s) {
  match s {
    Circle(r) => 3 * r * r,
    Rect(w, h) => w * h,
    Origin => 0,
  }
}
inspect(area(Shape.Rect(2.0, 3.0)))          # => 6.0
mut seen = {}
seen[Shape.Origin] = 'origin'
inspect(seen[Shape.Origin])                  # => 'origin'
inspect(Set(Shape.Origin, Shape.Origin).size())  # => 1
```

### 2.10 Effects

`perform` invokes an operation whose meaning the enclosing `handle`
decides. A continuation is multi-shot.

```culebra
effect fn ask()

inspect(handle {
  perform ask() * 2
} with ask(resume) {
  resume(21)
})  # => 42
```

A clause that never calls `resume` discards the rest of the
computation — that is exactly an exception. `with return(v) { ... }`
maps the normal-completion value.

### 2.11 Modules

`export` and `import` are top-level only, so the dependency graph is
known at parse time.

```culebra
# lib.cul
let greet = fn (n) {
  "hello, {n}"
}
export {greet}
```

```culebra
# doctest: skip
# main.cul
import lib from './lib.cul'
inspect(lib.greet('world'))  # => 'hello, world'
```

The path is a single-quoted literal resolved relative to the importing
file. Each module is evaluated once; a cycle is an `ImportError`.

### 2.12 Optional type annotations

Annotations are checked at four boundaries — assignment, parameter
passing, return, and a field write — and nowhere else. `Long | String` is a union,
`T?` is `T | Nil`, and `Array<Long>` documents the element type
without checking it elementwise.

```culebra
show = fn (x: Long | String) -> String {
  to_string(x)
}
inspect(show(1))     # => '1'
inspect(show('hi'))  # => 'hi'
```

## 3. What does not carry over

Each row is a habit from another language that fails, or silently
produces something else, in Culebra.

| Reaching for | Culebra |
|---|---|
| `'text {x}'` interpolating | only `"..."` interpolates; `'...'` is literal |
| `puts` / `console.log` / `print(x)` adding a newline | `inspect(x)` quoted debug form, `println(x)` raw + newline, `print(x)` raw |
| `this` | `self` |
| `a is b` / `a === b` | `same(a, b)` |
| a destructor named `drop()` / `__del__` | `__drop__()`; `drop` is an ordinary method name |
| `x \|> f()` on one term | `x.f()`; `\|>` is a low `.`, for going on after an operator: `a * b \|> f()` is `(a * b).f()` |
| `{1, 2}` / `{3}` as a Set | Braces are an Object's. A Set is `Set(1, 2)`, `Set(x)`, `Set()` |
| `a \| b`, `a & b` on sets | methods: `a.union(b)`, `a.intersect(b)`, `a.diff(b)` |
| `{a: 1} + {b: 2}` | `TypeError`. There is no Object merge operator |
| `s[0]` on a String | `TypeError`. `s.slice(0, 1)`, or `s.byte_at(0)` for a byte: both take byte offsets |
| `-7 % 3 == 2` (Python) | `-1` — the sign follows the dividend, as in C |
| `-7 / 2 == -4` (Python) | `-3` — Long division truncates toward zero |
| `if c { x = 1 } else { x = 2 }` then reading `x` | `NameError` at load: each arm is its own scope. Write `x = if c { 1 } else { 2 }` |
| `if [] { }`, `if '' { }` | `TypeError`. Only `Bool`, `Long` and `Float` are testable |
| `0 == false` | `false` — there is no cross-type coercion |
| `.length` / `.count` | `.size()`. A missing property is `nil`, so `.length` is `nil`, not an error |
| `it.size()` / `it.empty()` on an iterator or a Range | `TypeError`: a lazy sequence has no length until walked. `it.count()` consumes it; `it.collect().size()` keeps the elements |
| `.append(x)` | `.push(x)` |
| `xs.sort(\|a, b\| ...)` — a comparator | a *key*: `xs.sorted_by(\|x\| (desc(x.a), x.b))` is by `a` descending, then `b`; `reverse: true` turns it all. Stable. No `<=>` |
| `unique()` | `distinct()` |
| `xs.take(n)` / `xs[:n]` | `xs.slice(0, n)`. `take` is an Iterator method — `xs.iter().take(n).collect()` |
| `obj.items()` / `obj.entries()` / `obj.to_array()` | `for k, v in obj`, or `obj.keys().map(\|k\| (k, obj[k]))` |
| `del a[i]` / `a.splice(i, 1)` | `a.remove_at(i)`, which returns the removed element |
| `obj['missing']` | `KeyError`. `obj.missing` is `nil`; `obj.get('missing', dflt)` takes a fallback |
| `'ab' * 3` | `TypeError`. There is no string repetition operator |
| `"\0"`, `"\d+"` | `SyntaxError`: unknown escape. The byte 0 is `"\x00"`; a regex goes in single quotes, `'\d+'` |
| `s.find(x)` / `s.indexOf(x)` | `s.index_of(x)` — a byte offset, `-1` when absent |
| `s.ljust(10)` / `s.padStart(10)` / `s.zfill(5)` | the interpolation format spec: `"{s:<10}"`, `"{n:05}"` |
| `s.split()` with no argument, splitting on whitespace | `s.split_whitespace()`. `split` always takes a separator |
| assigning to a parameter | parameters are immutable — `ImmutableError` |
| `x = 1` twice in one scope | `ImmutableError`. Declare `mut x = 1` |
| `stats = {n: 0}` then `stats.n += 1` | `ImmutableError`: an Object literal's keys are immutable even when the binding is `mut`. Write `{mut n: 0}` |
| `Random.int(1, 6)` rolling a die | the upper bound is exclusive: `Random.int(1, 7)` |
| `for i, v in xs` | `ValueError`. Index and value together: `for i, v in xs.enumerate()` |
| `and` / `or` / `not` | `&&` / `\|\|` / `!` |
| `elif` | `else if` |
| `#` only, or `//` only, for comments | both work, plus `/* ... */` |
| `async` / `await` | absent by design — I/O blocks; use `Isolate` / `Parallel` |
| a package manager | the whole standard library is in scope with no `import` |

Two that yield a value rather than an error, and so are easy to miss:

```culebra
# split returns a StringView: a String to `is` and to String parameters,
# but type_of differs
inspect(type_of('a,b'.split(',')[0]))  # => 'StringView'

# a match no arm covers is nil, not an error — and `lint` only says so
# when the subject is an enum, so give every other match a `_` arm
inspect(match 9 {
  0 => 'zero',
})  # => nil
```

### Idioms

The rows above fail loudly. These ones run — they are just not how the
language is written, and nothing will tell you so. Prefer the right
column.

Porting from another language: its `if/elif/else` or `case`/`switch`
chains map onto `match`/`cond` here, not onto a literal `if`/`else if`
chain — carrying the source's control-flow shape over verbatim is the
single most common transfer mistake.

| Works, but | Write |
|---|---|
| `if c { a } else { b }` as a value | `c ? a : b` |
| `if` / `else if` chain yielding a value | one value against constants: `match`; unrelated conditions: `cond` |
| `ClassName.new(...)` | `ClassName(...)` — a `class`-defined type is callable and desugars to its constructor |
| `new(x, y) { self.x = x; self.y = y }` | `new(@x, @y) {}` — a field parameter stores into its field |
| `self.count += 1` in a method body | `@count += 1`: `@name` is `self.name`. The object itself stays `self` (`f(self)`); outside a method `@name` is a `NameError` |
| `type_of(x) == "Long"`, `type_of(x) == "String" \|\| type_of(x) == "StringView"` | `x is Long`, `x is String` — `x !is T` for the opposite; a type pattern, so `Long?` allows nil |
| `f(workers: workers, timeout: timeout)` | `f(workers:, timeout:)` — a keyword named for the variable holding its value drops the value; `{x}` does the same in an object |
| `"a" + x + "b"` (splicing literal text around a value) | `"a{x}b"` |
| `i = i + 1` | `i += 1` |
| `x.size() == 0` / `> 0` | `x.empty()` / `!x.empty()` |
| `mut i = 0` alongside a loop, `i += 1` | `for i, v in xs.enumerate()` |
| `mut out = []` + `for` + `out.push(f(x))` | `xs.map(f)` — same for `filter` |
| `s += x` in a loop | push to an Array, then `join('')`; each `+=` copies `s` |
| `mut t = {}` + `for` + `t[k] = v` | `xs.map(\|x\| (k(x), v(x))).to_object()` |
| `mut found = false` + `while !found` | `for x in xs { … break }`, or `xs.find(p)` |
| `mut hit = false` + `for` + `if p(x) { hit = true; break }` | `xs.any(p)` (`xs.all(p)` for the inverse) |
| `"a\n" + "b\n"` | a `"""` block |
| `.map(fn (x) { expr })` | `.map(\|x\| expr)` |
| `range(0, n)` | `range(n)` |
| `iota(n).map(\|_\| v)` | `repeat(n, v)` |
| `for i in 0..xs.size() { xs[i] … }` | `for x in xs` |
| `mut i = start; while i < end { …; i += 1 }` | `for i in start..end { … }` |
| `match n { k if k < 10 => … }` / `x >= lo && x < hi` | `match n { ..10 => … }` — a range pattern; `(lo..hi).contains(x)` for the test alone |
| `{k1: v1, k2: obj.k2, k3: obj.k3}` (copy every field to change one) | `{...obj, k1: v1}` |
| `(p[0], p[1], z)` | `(...p, z)` |
| `mut o = {}` + copying every key but one | `let {password, ...safe} = user` — an object pattern's `...rest` binds the entries it did not name |
| `Synth.` before every call in a block | `let {*} = Synth` at the block's head (a stdlib namespace written in Culebra) |
| `if cond { stmt }` — single statement, no `else` | `stmt if cond` (`stmt unless cond` for the negation) |
| `if x == nil { x = v }` / `if !d.has(k) { d[k] = v }` | `x ??= v` / `d[k] ??= v` — also targets `obj.key` |
| `"{a.b(c).d ?? e}"` — a long/nested expression inline | `let x = a.b(c).d ?? e`, then `"{x}"` |

`cond` is a `match` with no subject, so a chain of unrelated tests is
`cond { a > 1 => …, b < 2 => …, _ => … }`. A loop that must report
whether it finished takes a `nobreak` block instead of a flag.

This holds for every documented constructor: `Channel()` is
`Channel.new()`, which is how the index in section 4 spells it.

## 4. Signature index

Receivers are named by convention: `s` a String, `a` an Array, `o` an
Object, `it` an Iterator, `re` a compiled Regex, `f` an open File. An
entry with no receiver at all (`contains(x)` under **Set methods**,
`json()` under **Http**) is a method on that group's own type. A group
marked **(experimental)** is opt-in at build time and may be missing from
a released binary; its section in [`stdlib.md`](stdlib.md) says so.

The namespaces in the table at the end are named, not listed.
`culebra docs stdlib <name>` prints one chapter whole, intro and
subsections together. For the stateful subsystems among them (a view and
a frame loop, an open connection, a grammar, an emitter) the signatures
say what to call but not in what order, against what, or what owns the
result: read the chapter before writing against one, because guessing
from a signature produces code that lints and does not run.

<!-- BEGIN GENERATED: signature index -->

**String methods** — s.size() -> Long; s.empty() -> Bool; s.presence() -> String | StringView | Nil; s.upper() -> String; s.lower() -> String; s.capitalize() -> String; s.title() -> String; s.normalize(form: StringLike = "NFC") -> String; s.eq_ignore_case(other: StringLike) -> Bool; s.reverse() -> String; s.repeat(n: Long) -> String; s.truncate(max: Long, ellipsis: StringLike = "...") -> String; s.trim() -> String; s.trim_start(chars: StringLike = "") -> String; s.trim_end(chars: StringLike = "") -> String; s.tr(from: StringLike, to: StringLike) -> String; s.split(sep: StringLike, limit: Long = 0) -> Array<StringView>; s.rsplit(sep: StringLike, limit: Long = 0) -> Array<StringView>; s.split_whitespace() -> Array<StringView>; s.split_once(sep: StringLike) -> Tuple | Nil; s.rsplit_once(sep: StringLike) -> Tuple | Nil; s.split_iter(sep: StringLike) -> Iterator<StringView>; s.lines() -> Array<StringView>; s.replace(pat: String | Regex, repl: String | Function) -> String; s.contains(sub: StringLike) -> Bool; s.count(sub: StringLike) -> Long; s.starts_with(prefix: StringLike) -> Bool; s.ends_with(suffix: StringLike) -> Bool; s.index_of(sub: StringLike, start: Long = 0) -> Long; s.last_index_of(sub: StringLike) -> Long; s.strip_prefix(prefix: StringLike) -> String; s.strip_suffix(suffix: StringLike) -> String; s.replace_first(pat: String | Regex, repl: String | Function) -> String; s.is_digit() -> Bool; s.is_alpha() -> Bool; s.is_alnum() -> Bool; s.is_space() -> Bool; s.is_ascii() -> Bool; s.slice(start: Long, end: Long) -> StringView; s.view() -> StringView; s.to_string() -> String; s.iter() -> Iterator<StringView>; s.code_points() -> Iterator<Long>; s.code_point_indices() -> Iterator<Tuple>; s.graphemes() -> Iterator<StringView>; s.words() -> Iterator<Tuple>; s.sentences() -> Iterator<StringView>; s.bytes() -> Iterator<Long>; s.byte_at(i: Long) -> Long; String.from_code_point(cp: Long) -> String; String.from_code_points(cps: Array) -> String; String.from_bytes(bytes: Array) -> String; String.pack(type: String | Class, values: Array, endian: String = "little") -> String; String.unpack(type: String | Class, data: StringLike, at: Long = 0, count: Long? = nil, into: Array? = nil, endian: String = "little") -> Array; String.pack_size(type: String | Class) -> Long

**Array methods** — a.size() -> Long; a.empty() -> Bool; a.presence() -> Array | Nil; a.push(x: Any) -> Nil (mutating); a.pop() -> Any (mutating); a.clear() -> Nil (mutating); a.extend(other: Array) -> Nil (mutating); a.insert(i: Long, x: Any) -> Nil (mutating); a.remove_at(i: Long) -> Any (mutating); a.get(i: Long, fallback: Any) -> Any; a.slice(start: Long, end: Long) -> Array; a.join(sep: String) -> String; a.contains(v: Any) -> Bool; a.index_of(v: Any) -> Long; a.last_index_of(v: Any) -> Long; a.reverse() -> Nil (mutating); a.reversed() -> Array; a.distinct() -> Array; a.flatten() -> Array; a.map(f: Function) -> Array; a.filter(p: Function) -> Array; a.for_each(f: Function) -> Nil; a.reduce(init: Any, f: Function) -> Any; a.find(p: Function) -> Any; a.any(p: Function) -> Bool; a.all(p: Function) -> Bool; a.flat_map(f: Function) -> Array; a.sum() -> Long | Float; a.product() -> Long | Float; a.min() -> Any; a.max() -> Any; a.min_by(f: Function) -> Any; a.max_by(f: Function) -> Any; a.collect() -> Array; a.to_array() -> Array; a.to_set() -> Set; a.to_tuple() -> Tuple; a.to_object() -> Object; a.group_by(f: Function) -> Object; a.partition(p: Function) -> Tuple; a.partition_point(p: Function) -> Long; a.unzip() -> Tuple; a.sort(reverse: Bool = false) -> Nil (mutating); a.sorted(reverse: Bool = false) -> Array; a.sort_by(f: Function, reverse: Bool = false) -> Nil (mutating); a.sorted_by(f: Function, reverse: Bool = false) -> Array

**Object methods** — o.size() -> Long; o.empty() -> Bool; o.presence() -> Object | Nil; o.keys() -> Array; o.values() -> Iterator; o.has(key: String) -> Bool; o.get(key, fallback) -> Any; o.get_or_put(key, init) -> Any (mutating); o.remove(key: String) -> Nil (mutating)

**Set methods** — size(); empty() -> Bool; presence(); contains(x) -> Bool; union(b); intersect(b); diff(b); sym_diff(b); subset(b) -> Bool; superset(b) -> Bool; to_array(); iter(); add(x); remove(x)

**Iterator methods** — iter(); it.map(f); it.filter(p); it.take(n); it.skip(n); it.take_while(p); it.skip_while(p); it.step_by(n); it.distinct(); it.tap(f); it.scan(init, f); it.flatten(); it.chunk_by(f); it.chunks(n); it.windows(n); it.flat_map(f); it.chain(other); it.zip(other); it.enumerate(); it.collect(); it.to_array(); it.sorted(reverse: false); it.sorted_by(f, reverse: false); it.join(sep); it.for_each(f); it.reduce(init, f); it.find(p); it.any(p); it.all(p); it.count(); it.first(); it.last(); it.nth(n); it.position(p); it.contains(v); it.sum(); it.product(); it.min(); it.max(); it.min_by(f); it.max_by(f); it.to_set(); it.to_object(); it.group_by(f); it.partition(p); it.unzip()

**Core built-ins** — to_long(v: Any, *, base: Long = 10) -> Long; to_float(v: Any) -> Float; to_string(v: Any) -> String; class_of(v: Any) -> Object?; same(a: Any, b: Any) -> Bool; desc(x: Any) -> Desc; type_of(v: Any) -> String; range(n: Long, *, step: Long = 1) -> Iterator; range(start: Long, end: Long, *, step: Long = 1) -> Iterator; iota(n: Long) -> Array; iota(start: Long, end: Long) -> Array; repeat(n: Long, value: Any) -> Array; grid(x_range: Range, y_range: Range) -> Iterator

**Math** — Math.pi; Math.e; Math.inf; Math.nan; Math.abs(x: Long|Float) -> Long|Float; Math.min(a, ...) -> Long|Float; Math.max(a, ...) -> Long|Float; Math.log(x: Long|Float) -> Float; Math.log2(x: Long|Float) -> Float; Math.exp(x: Long|Float) -> Float; Math.sqrt(x: Long|Float) -> Float; Math.sin(x) -> Float; Math.cos(x) -> Float; Math.tan(x) -> Float; Math.asin(x) -> Float; Math.acos(x) -> Float; Math.atan(x) -> Float; Math.atan2(y, x) -> Float; Math.floor(x: Long|Float) -> Long; Math.ceil(x: Long|Float) -> Long; Math.round(x: Long|Float) -> Long; Math.f32(x: Long|Float) -> Float; Math.pow(base: Long, exp: Long) -> Long; Math.sign(x: Long) -> Long; Math.clamp(x: Long|Float, lo: Long|Float, hi: Long|Float) -> Long|Float; Math.wrap(x: Long, n: Long) -> Long

**IO** — IO.inspect(x: Any) -> Nil; IO.print(x: Any) -> Nil; IO.println(x: Any = '') -> Nil; IO.input() -> String; IO.stdin() -> Stdin; .read(); .read(n: Long); .lines(); IO.einspect(x: Any) -> Nil; IO.eprint(x: Any) -> Nil; IO.eprintln(x: Any) -> Nil; IO.stdin_is_terminal() -> Bool; IO.stdout_is_terminal() -> Bool; IO.stderr_is_terminal() -> Bool; IO.capture(f: Function) -> String

**FS** — FS.join(parts...: String) -> String; FS.sep() -> String; FS.basename(path: String) -> String; FS.dirname(path: String) -> String; FS.extension(path: String) -> String; FS.stem(path: String) -> String; FS.read(path: String) -> String; FS.write(path: String, content: String) -> Nil; FS.exists(path: String) -> Bool; FS.is_file(path: String) -> Bool; FS.is_dir(path: String) -> Bool; FS.size(path: String) -> Long; FS.list_dir(path: String) -> Array<String>; FS.mkdir(path: String) -> Nil; FS.temp_dir() -> String; FS.mkdtemp(prefix: String) -> String; FS.remove(path: String, recursive: Bool = false) -> Nil; FS.rename(src: String, dst: String) -> Nil; FS.copy(src: String, dst: String, recursive: Bool = false) -> Nil; FS.chmod(path: String, mode: Long) -> Nil; FS.chown(path: String, owner = nil, group = nil) -> Nil; FS.stat(path: String) -> Object; FS.walk(path: String) -> Array<String>; FS.glob(pattern: String) -> Array<String>; FS.watch(path: String, recursive: Bool = true, match: Array? = nil) -> WatchHandle; FS.abspath(path: String) -> String; FS.realpath(path: String) -> String; FS.normpath(path: String) -> String; FS.is_abs(path: String) -> Bool; FS.symlink(target: String, link: String) -> Nil; FS.readlink(path: String) -> String; FS.is_symlink(path: String) -> Bool; p.join(other); p.resolve(); p.exists(); p.is_file(); p.is_dir(); p.read(); p.write(content); p.mkdir(); p.remove(recursive=false); p.rename(dst); p.list(); p.glob(pattern); p.walk(); p.str()

**File** — File.open(path: String, mode: String = "r") -> File; File.with(path: String, mode: String = "r", fn: Function) -> Any; f.read() -> String; f.read(n: Long) -> String; f.lines() -> Iterator<String>; f.chunks(n: Long) -> Iterator<String>; f.write(data: String) -> Nil; f.flush() -> Nil; f.sync() -> Nil; f.truncate(size: Long) -> Nil; f.seek(offset: Long, whence: String = "set") -> Nil; f.tell() -> Long; f.close() -> Nil

**Time** — Time.now() -> Instant; Time.monotonic() -> Float; Time.sleep(secs: Float) -> Nil; Time.from_iso(s: String) -> Instant; Time.from_unix(secs: Long|Float) -> Instant; Time.from_parts(p: Object, utc: Bool = false) -> Instant; Time.parse(s: String, fmt: String) -> Instant; t.iso(utc: true) -> String; t.format(fmt: String, utc: false) -> String; t.parts(utc: false) -> Object; t.weekday(utc: false) -> Long; t.add(years=0, months=0, days=0, hours=0, minutes=0, seconds=0, utc: false) -> Instant; t.start_of(unit: String, utc: false) -> Instant; t.unix() -> Float; t.unix_nanos() -> Long; d.seconds() / .milliseconds() / .minutes() / .hours() / .days() -> Float; d.abs() -> Duration

**Random** — Random.seed(n: Long) -> Nil; Random.int(lo: Long, hi: Long) -> Long; Random.uniform(lo: Float, hi: Float) -> Float; Random.gauss(mu: Float, sigma: Float) -> Float; Random.shuffle(a: Array) -> Nil; Random.weighted_choice(pop: Array, weights: Array) -> Any; Random.choice(pop: Array) -> Any

**Sys** — Sys.exit(code: Long) -> Nil; Sys.on_uncaught(f: Function) -> Nil; Sys.env(name: String, fallback = '') -> Any; Sys.set_env(name: String, value: String) -> Nil; Sys.getcwd() -> String; Sys.chdir(path: String) -> Nil; Sys.data_dir(app: String) -> String; Sys.os() -> Object; Sys.time() -> Float; Sys.memory_footprint() -> Long?; Sys.recursion_limit() -> Long; Sys.set_recursion_limit(limit: Long) -> Nil

**JSON** — JSON.stringify(v, indent=0, sort_keys=false, lines=false) -> String; JSON.parse(s, lines=false, number_mode='auto', jsonc=false) -> Any

**Args** — Args.parse(argv: Array<String>, spec: Object) -> Object; Args.try_parse(argv, spec) -> Object; Args.help(spec: Object) -> String

**Proc** — Proc.run(cmd: Array<String>, cwd=nil, env=nil, input="", check=false, timeout=0, share=nil, inherit_env=true, stdin="pipe", stdout="pipe", stderr="pipe") -> Object; Proc.all(commands: Array<Array<String>>, limit: Long = <cpus>, timeout: Long = 0, fail_fast: Bool = false, retries: Long = 0, share: Object? = nil, inherit_env: Bool = true) -> Array<Object>; Proc.race(commands: Array<Array<String>>, share: Object? = nil, inherit_env: Bool = true) -> Object; Proc.spawn(cmd: Array<String>, cwd=nil, env=nil, input="", share=nil, inherit_env=true, stdin="pipe", stdout="pipe", stderr="pipe") -> handle; h.wait(); h.poll(); h.kill(sig = 15); Proc.exec(cmd: Array<String>, env=nil, inherit_env=true) -> Nil

**Isolate** — Isolate.spawn(fn, *args) -> handle; h.join(); h.poll(); h.drop(); Isolate.spawn_source(source, *args, name = "<source>") -> handle; Channel.new(cap = 1) -> (tx, rx); tx.send(v); tx.clone(); rx.clone(); tx.drop(); rx.drop(); rx.recv(); rx.try_recv(); rx.drain(max = nil); Channel.fan_in(items: [rx]) -> rx; Channel.fan_in(items, fn) -> rx; Parallel.map(items, fn, limit = <cores>); Parallel.each(items, fn, limit = <cores>); Parallel.map_settled(items, fn, limit = <cores>); Parallel.race(items, fn, limit = <cores>); Signal.notify(tx); Signal.reset(); SharedBuffer.new(count, type: Class) -> buffer; SharedBuffer.file(path, count, type: Class) -> buffer; SharedBuffer.shared(count, type: Class) -> buffer; buffer.with_lock(fn)

**Matchers** — assert_true(x: Bool, label: String? = nil) -> Nil; assert_false(x: Bool, label: String? = nil) -> Nil; assert_eq(a, b, label: String? = nil) -> Nil; assert_ne(a, b, label: String? = nil) -> Nil; assert_lt(a, b, label: String? = nil) -> Nil; assert_le(a, b, label: String? = nil) -> Nil; assert_gt(a, b, label: String? = nil) -> Nil; assert_ge(a, b, label: String? = nil) -> Nil; assert_throws(kind: String, f: Function, *, message: String? = nil) -> Any; assert_close(a, b, tol: Float, label: String? = nil) -> Nil

**Regex** — Regex.compile(pattern) -> Regex; Regex.compile(pattern, flags) -> Regex; Regex.escape(s) -> String; Regex.interp(x) -> String; Regex.find(pattern, s); Regex.match(pattern, s); Regex.find_all(pattern, s); Regex.test(pattern, s); Regex.split(pattern, s); Regex.replace_all(pattern, s, repl) -> String; Regex.replace_first(pattern, s, repl) -> String; re.test(s) -> Bool; re.find(s); re.match(s); re.find_all(s) -> [Match]; re.find_all_str(s) -> [String]; re.find_all_index(s) -> [Long]; re.count(s) -> Long; re.find_iter(s) -> Iterator<Match>; re.replace_all(s, repl) -> String; re.replace_first(s, repl) -> String; re.split(s) -> [String]

**Http** — json(); Http.get(url, headers=nil, timeout=0, follow_redirects=true); Http.delete(url, headers=nil, timeout=0, follow_redirects=true); Http.head(url, headers=nil, timeout=0, follow_redirects=true); Http.post(url, body="", content_type="text/plain", headers=nil, timeout=0, follow_redirects=true); Http.put(url, body="", content_type="text/plain", headers=nil, timeout=0, follow_redirects=true); Http.request(method, url, body="", content_type="text/plain", headers=nil, timeout=0, follow_redirects=true); Http.sse(url, on_event, headers=nil, timeout=0, follow_redirects=true) -> Object; Http.client(base_url, headers=nil, timeout=0, follow_redirects=true) -> Object; Http.server() -> Object; Http.ws(url) -> Object; srv.static(mount, dir); sink.write(chunk); srv.bind(port, host="0.0.0.0") -> Long; srv.serve(workers=0); srv.serve_async(workers=0); srv.listen(port, host="0.0.0.0", workers=0); srv.listen_async(port, host="0.0.0.0", workers=0) -> Long; srv.stop(); srv.close(); ws.receive(); ws.try_receive(); ws.send(msg); ws.set_timeout(ms); ws.close(); ws.is_open()

**Encoding** — Encoding.html; Encoding.html.escape(s) -> String; Encoding.html.unescape(s) -> String; Encoding.base64; Encoding.base64.encode(s) -> String; Encoding.base64.decode(s) -> String; Encoding.hex; Encoding.hex.encode(s) -> String; Encoding.hex.decode(s) -> String; Encoding.url; Encoding.url.encode(s) -> String; Encoding.url.decode(s) -> String; Encoding.utf16; Encoding.utf16.encode(s: String, bom: Bool = false) -> String; Encoding.utf16.decode(bytes: String) -> String

**Compress** — Compress.gzip(data: String) -> String; Compress.gunzip(data: String) -> String; Compress.deflate(data: String, level: Long = -1) -> String; Compress.zip(files: Object | Dir) -> String

**Hash** — Hash.sha256(data: String) -> String; Hash.sha1(data: String) -> String; Hash.sha512(data: String) -> String; Hash.md5(data: String) -> String; Hash.hmac_sha256(key: String, data: String) -> String; Hash.hmac_sha1(key: String, data: String) -> String; Hash.hmac_sha512(key: String, data: String) -> String

**CSV** — CSV.parse(text, delimiter=",", header=false, types=nil) -> Array; CSV.stringify(rows: Array, delimiter: String = ",") -> String

**Env** — Env.parse(text: String) -> Object; Env.load(path: String = ".env", override: Bool = false) -> Object

**UUID** — UUID.v4() -> String; UUID.v7() -> String

**Log** — Log.debug(msg: String, fields: Object = {}); Log.info(msg, fields = {}); Log.warn(msg, fields = {}); Log.error(msg, fields = {}); Log.with(fields: Object) -> logger; Log.set_level(level: String) -> Nil; Log.set_format(format: String) -> Nil

**TOML** — TOML.parse(text: String) -> Object; TOML.stringify(v: Object, sort_keys: Bool = false) -> String

**Deque** — Deque.new(); d.push_back(x); d.push_front(x); d.pop_back() -> Any; d.pop_front() -> Any; d.peek_back() -> Any; d.peek_front() -> Any; d.size(); d.empty(); d.to_array() -> Array; d.iter() -> Iterator; to_string(d)

**PriorityQueue** — PriorityQueue.new(*, key: Function | Nil = nil, reverse: Bool = false); pq.push(x); pq.pop() -> Any; pq.peek() -> Any; pq.size(); pq.empty(); to_string(pq) -> String

**Dir** — Dir.disk(path: String | Path) -> Dir; Dir.memory(files: Object) -> Dir; Dir.embedded(name: String) -> Dir; Dir.zip(path: String | Path = nil, *, bytes: String = nil) -> Dir; d.read(path); d.list_dir(path); d.exists(path); d.is_file(path); d.is_dir(path); d.size(path); d.read_at(path, at, size); d.files(); d.glob(pattern); d.copy_to(dest)

### Read the chapter for these

| Namespace | Signatures | What it is |
|---|---:|---|
| `Tensor` | 52 | N-dimensional numeric tensor with a BLAS-backed lazy graph |
| `Term` | 27 | terminal color, cursor control, size, and key/mouse input for TUIs |
| `XML` | 12 | parse / search (an XPath subset) / stringify XML; a lazy event stream for large documents |
| `SQLite` | 10 | embedded SQL database (query / execute / prepared statements / transactions) |
| `Canvas` | 70 | immediate-mode 2D framebuffer for games (shapes, sprites, offscreen targets, text, keys/mouse/gamepad, window controls) |
| `Scene` | 216 | retained-mode 3D renderer for procedural geometry |
| `Net` | 22 | raw TCP / UDP sockets and name resolution (the layer under `Http`) |
| `Desktop` / `Webview` | 10 | native WebView desktop app: local HTTP server + window, one call |
| `Vector2` | 9 | minimal 2D float vector for graphics/game code (also stands in for a "Point") |
| `Vector3` | 9 | the 3D counterpart of `Vector2` |
| `PEG` | 32 | PEG parser generator: write a grammar, get a syntax tree |
| `CodeGen` | 150 | build a small language's IR by hand and run it |
| `StateMachine` | 8 | hierarchical state machine, with a text DSL |
| `FST` | 14 | compiled read-only dictionary: prefix, predictive and fuzzy search |
| `Search` | 9 | full-text index over your own documents, ranked |
| `Audio` | 90 | sound for any program, with or without a window: WASM-4 tones, samples, streamed music, synthesised PCM, the microphone |
| `MIDI` | 10 | input from a MIDI keyboard or wind controller, and output to one |
| `LLM` | 15 | a client for LLMs: one step with a provider (the Messages API or Chat Completions), a conversation that runs your functions as tools, or a request as it is |
| `Llama` | 8 | a model run in this process: load a GGUF file, then `generate` or `chat` (a build option) |
| `Kauai` | 5 | songs written in Kauai, read, checked and played on the Audio runtime |
| `Synth` | 68 | sound written as an expression, built as an `Audio.Graph` when it renders |
| `Page` | 1 | the browser page running the program, as a WebSocket |

<!-- END GENERATED -->

## 5. Templates

### CLI tool

```culebra
# doctest: skip
spec = {
  name: 'greet',
  args: [
    {name: 'who', doc: 'who to greet'},
    {name: 'times', type: 'Long', default: 1, doc: 'repeat count'},
  ],
}
args = Args.parse(Sys.argv, spec)
for _ in range(args.times) {
  println("hello, {args.who}")
}
```

### HTTP request

```culebra
# doctest: skip
r = Http.get('https://example.com/api', headers: {Accept: 'application/json'})
if !r.ok {
  throw "HTTP {r.status}: {r.reason}"
}
println(r.json().title)
```

### File processing

```culebra
# doctest: skip
counts = File.with('input.txt', 'r', fn (f) {
  mut n = {}
  for line in f.lines() {
    for w in line.trim().lower().split(' ') {
      k = w.to_string()
      n[k] = n.get(k, 0) + 1
    }
  }
  n
})
for k in counts.keys().sorted() {
  println("{k}\t{counts[k]}")
}
```

### Test file

```culebra
# doctest: skip
# test_math.cul
@test
fn adds() {
  assert_eq(1 + 2, 3)
}

@parametrize([(1, 2, 3), (10, 20, 30)])
fn adds_each(a, b, want) {
  assert_eq(a + b, want)
}
```

Where to go next
----------------

- Tutorial with rationale: [`handbook.md`](handbook.md)
- Formal grammar and evaluation rules: [`language.md`](language.md)
- Full API reference with prose: [`stdlib.md`](stdlib.md)
- Binary builds and embedding: [`deployment.md`](deployment.md)
