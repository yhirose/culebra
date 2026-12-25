#pragma once
// culebra PEG grammar — single source of truth.
// parser.h loads it (or the prebuilt grammar_blob.gen.h); tools/gen_grammar_blob.cc
// serializes it into grammar_blob.gen.h. Regenerate with `just gen-blob`.
namespace culebra {

const auto grammar_ = R"(
  PROGRAM                  <-  _ STATEMENTS _
  STATEMENTS               <-  (STATEMENT (_sp_ (';' / _nl_) (_ STATEMENT)?)*)?
  STATEMENT                <-  STATEMENT_BASE (_sp_ !_nl_ (STMT_MODIFIER_IF / STMT_MODIFIER_UNLESS))?
  STATEMENT_BASE           <-  DEBUGGER / RETURN / THROW / YIELD_FROM / YIELD / BREAK / CONTINUE / DEFER / IMPORT_STMT / EXPORT_STMT / EFFECT_FN_DECL / MULTIFN_DECL / ENUM_DECL / CLASS_DECL / TRAIT_DECL / LEXICAL_SCOPE / EXPRESSION
  # Ruby-style trailing statement modifier: `stmt if cond` / `stmt unless
  # cond`. Parses as STATEMENT = [STATEMENT_BASE, (STMT_MODIFIER_IF |
  # STMT_MODIFIER_UNLESS)]; desugar_postfix_modifiers (parser.h) rewrites it,
  # after AST optimization, into an ordinary IF node so both backends reuse
  # eval_if / compile_if unchanged. `culebra fmt` never desugars (parse_for_format
  # skips it) and prints the modifier form verbatim as its own one-line shape.
  STMT_MODIFIER_IF         <-  if _sp_ !_nl_ EXPRESSION
  STMT_MODIFIER_UNLESS     <-  unless _sp_ !_nl_ EXPRESSION

  # Module system (§25). `import name from "./path"` binds the file's
  # `export { ... }` value to `name`. String-literal paths only.
  IMPORT_STMT              <-  import _ IDENTIFIER _ from _ STRING
  EXPORT_STMT              <-  export _ '{' _ (IDENTIFIER (_ ',' _ IDENTIFIER)* _ ','?)? _ '}'

  # Top-level named function declaration. Multiple declarations with
  # the same name and different parameter type signatures form a
  # multimethod (free fn only). Anonymous `fn(...) {...}` keeps its
  # existing role inside expressions. Optional leading decorators
  # transform the declared fn value before binding it to the name —
  # see DECORATOR below.
  MULTIFN_DECL             <-  (DECORATOR (_ DECORATOR)* _)? fn _ CLASS_HEAD _ PARAMETERS (_ RETURN_TYPE)? _ BLOCK

  # Algebraic effects (thin slice). `effect fn op(...)` with no body
  # declares an effect operation that `perform op(...)` may invoke; with a
  # body it is an effectful function whose calls to other effect fns /
  # `perform` are suspension points. Both shapes are lowered, at parse
  # time, onto a state-class CPS lowering (see effects_transform.h).
  EFFECT_FN_DECL           <-  effect _ fn _ CLASS_HEAD _ PARAMETERS (_ RETURN_TYPE)? (_ BLOCK)?

  CLASS_DECL               <-  (DECORATOR (_ DECORATOR)* _)? class _ CLASS_HEAD _ '{' _ (METHOD (_ METHOD)*)? _ '}'

  # `trait` declaration (§15). Methods are either signature-only (must
  # be supplied by the conforming class) or default-impl. Structural
  # conformance: any class whose own methods cover the required ones
  # (arity match) is treated as conforming automatically — no `impl`
  # block needed in this MVP.
  TRAIT_DECL               <-  (DECORATOR (_ DECORATOR)* _)? trait _ TRAIT_HEAD _ '{' _ (TRAIT_METHOD (_ TRAIT_METHOD)*)? _ '}'
  TRAIT_METHOD             <-  IDENTIFIER _ PARAMETERS (_ RETURN_TYPE)? (_ TRAIT_BODY)?
  # TRAIT_BODY wraps BLOCK so AstOptimizer keeps a distinct node
  # indicating "this method has a default impl" — BLOCK itself is
  # folded away by the optimizer.
  TRAIT_BODY               <-  BLOCK

  # `enum Name<T> { Ok(T), Err(String), None }` — a sum type. Each
  # VARIANT lowers to a variant-as-class: constructing `Name.Ok(v)`
  # makes an instance tagged with the variant name and the parent enum
  # name, with positional payload fields `_0.._n`. Nullary variants
  # (`None`) are singleton instances exposed as `Name.None`.
  # VARIANT_FIELD types are documentation in the MVP (payload arity is
  # what matters; runtime values are positional and untyped).
  ENUM_DECL                <-  (DECORATOR (_ DECORATOR)* _)? enum _ CLASS_HEAD _ '{' _ (VARIANT (_ ',' _ VARIANT)* _ ','?)? _ '}'
  VARIANT                  <-  IDENTIFIER (_ '(' _ (VARIANT_FIELD (_ ',' _ VARIANT_FIELD)*)? _ ')')?
  VARIANT_FIELD            <-  < TYPE_REF >

  # Class / trait / fn head with optional Generic type parameters:
  # `Box`, `Box<T>`, `Pair<K, V>`, `sort<T: Comparable>`. Captured into
  # a single token; the compiler and the static passes
  # peel off the outer name via parse_generic_head, then split args
  # into per-param `name: bound` pairs via parse_type_param. A bound
  # may be composite (`T: Hashable + Stringer`, all-of). Unbounded
  # params lower to Any; bounded ones lower to the bound trait(s) and
  # are enforced at dispatch / type_check time.
  CLASS_HEAD               <-  < IdentInitChar IdentChar* ( _sp_ '<' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ ':' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ '+' _sp_ [A-Z] [a-zA-Z_0-9]* )* )? ( _sp_ ',' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ ':' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ '+' _sp_ [A-Z] [a-zA-Z_0-9]* )* )? )* _sp_ '>' )? >
  # Trait declaration head: CLASS_HEAD plus an optional supertrait list
  # (`trait Ord: Eq`, `trait Cmp<T>: Eq, Show`). Captured as one token;
  # parse_trait_head splits the name (with generics) from the comma-
  # separated supertraits, whose methods are flattened into the trait.
  TRAIT_HEAD               <-  < IdentInitChar IdentChar* ( _sp_ '<' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ ':' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ '+' _sp_ [A-Z] [a-zA-Z_0-9]* )* )? ( _sp_ ',' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ ':' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ '+' _sp_ [A-Z] [a-zA-Z_0-9]* )* )? )* _sp_ '>' )? ( _sp_ ':' _sp_ [A-Z] [a-zA-Z_0-9]* ( _sp_ ',' _sp_ [A-Z] [a-zA-Z_0-9]* )* )? >

  # `@expr` before a `fn` / `class` declaration. The expression is any
  # CALL chain (`@deco`, `@deco(arg)`, `@module.deco(arg)`); it must
  # evaluate to a callable that takes the declared value and returns
  # the value to bind under the original name. Stacked decorators
  # apply bottom-up (innermost first), mirroring Python.
  # `@` as a binary matmul operator only matches inside expressions,
  # never at statement-prefix position, so the two uses are
  # unambiguous.
  DECORATOR                <-  '@' _ CALL
  # A class member is one of: a typed instance field (`x: Float32`,
  # `x: Float32 = 0.0` — the type annotation distinguishes it), a static
  # field (`static x = expr`), a getter method (`get name() { ... }`,
  # invoked without parens as `obj.name`), or a plain method (`f(a) { ... }`).
  # The typed field alternative must come first so its `: Type` is matched
  # before the bare-`=` static field. See MethodView / view_method.
  METHOD                   <-  MEMBER_MOD _ IDENTIFIER _ (TYPE_ANNOTATION (_ '=' _ EXPRESSION)? / '=' _ EXPRESSION / PARAMETERS (_ RETURN_TYPE)? _ BLOCK)
  # A single leading modifier: `static` (field/method) or `get` (getter).
  # `static` and `get` never combine, so one slot keeps METHOD's node
  # layout unchanged; the `< >` capture puts the matched keyword in the
  # MEMBER_MOD node's token (view_method reads it). `get` is contextual —
  # the `&(_ IdentInitChar)` lookahead (outside the capture, so the token
  # stays exactly "get") means it is a modifier only when an identifier
  # follows (the getter's name), so a member literally named `get`
  # (`get()`, `get: Int`) still parses as an ordinary identifier.
  MEMBER_MOD               <-  (< 'static' !IdentInitChar > / < 'get' !IdentInitChar > &(_ IdentInitChar))?

  DEBUGGER                 <-  debugger
  # `return if cond` / `return unless cond` (no value between `return` and the
  # modifier) is ambiguous with "return the value of this if-expression":
  # IDENTIFIER has no keyword exclusion (see is_keyword in parser.h), so once
  # the IF alternative fails here (no block follows), EXPRESSION falls through
  # PRIMARY's alternatives all the way to IDENTIFIER, which happily matches
  # bare `if`/`unless` as if they were 2-/6-letter variable names — silently
  # misparsing the modifier as RETURN's own value and leaving the condition
  # as unparseable leftover text. `&IF` reuses IF's own grammar (rather than
  # re-approximating "is a block coming") to tell the two shapes apart: only
  # attempt EXPRESSION when a real if-expression matches (`return if cond {
  # a } else { b }`, unaffected), or the next token isn't if/unless at all.
  RETURN                   <-  return (_sp_ !_nl_ (&IF / !(if / unless)) EXPRESSION)?
  THROW                    <-  throw _sp_ !_nl_ EXPRESSION
  YIELD_FROM               <-  yield _sp_ from _sp_ !_nl_ EXPRESSION
  YIELD                    <-  yield _sp_ !_nl_ EXPRESSION
  # An optional loop label targets an enclosing labelled loop instead of the
  # innermost one (`break outer`). The label must sit on the same line as the
  # keyword — `_sp_ !_nl_`, RETURN's rule above — so a bare `break` followed by
  # a line that starts with an identifier stays two statements. `!(if /
  # unless)` keeps the trailing statement modifiers (`break if done`) out of
  # the label slot, since IDENTIFIER does not exclude keywords.
  BREAK                    <-  break (_sp_ !_nl_ !(if / unless) LOOP_LABEL)?
  CONTINUE                 <-  continue (_sp_ !_nl_ !(if / unless) LOOP_LABEL)?
  DEFER                    <-  defer _ BLOCK
  LEXICAL_SCOPE            <-  BLOCK

  EXPRESSION               <-  DESTRUCTURE_ASSIGN / PLACE_ASSIGN / ASSIGNMENT / TRY / CONDITIONAL
  # Bit-or-free EXPRESSION used by parameter defaults (`|x = e|`), where a
  # top-level bit-or `|` would be ambiguous with the lambda close delimiter.
  ND_EXPRESSION            <-  DESTRUCTURE_ASSIGN / PLACE_ASSIGN / ASSIGNMENT / TRY / ND_CONDITIONAL
  # A clause has a match arm's shape, and its pattern is an arm's: `catch e`
  # binds whatever was thrown, `catch Timeout` takes only that.
  TRY                      <-  try _ BLOCK (_ CATCH_CLAUSE)+
  # An Object pattern and a block both open with `{`, so a clause whose
  # pattern does keeps its block on the line the head ends on: otherwise
  # `catch { err }` — a binding left out — would read `{ err }` as the
  # pattern and take a block statement on the next line for its body.
  CATCH_CLAUSE             <-  catch _ (&'{' ARM_PATTERN (_ GUARD)? _h_ BLOCK / !'{' ARM_PATTERN (_ GUARD)? _ BLOCK)

  ASSIGNMENT               <-  LET _ MUTABLE _ (AT_SELF AT_MEMBER / PRIMARY) (_h_ (ARGUMENTS / INDEX) / _ DOT)* (_ TYPE_ANNOTATION)? _ ASSIGN_OP _ EXPRESSION
  # `let` is optional: `let (a, b) = …` declares; bare `(a, b) = (b, a)`
  # (parallel / swap assignment) reassigns existing variables.
  DESTRUCTURE_ASSIGN       <-  LET _ MUTABLE _ (OBJECT_PATTERN / ARRAY_PATTERN / TUPLE_PATTERN) _ '=' _ EXPRESSION
  # Parallel assignment whose targets may be index / property chains:
  # `(p[i], p[j]) = (p[j], p[i])`, `(self.front, self.back) = …`. Sits after
  # DESTRUCTURE_ASSIGN, so an all-plain-name tuple still takes that (pattern)
  # path — a PATTERN cannot match a postfix chain, so only a target list with
  # at least one chain reaches here. Each target is assigned exactly as the
  # single-target form would, so this
  # form declares nothing new beyond what `x = v` does.
  PLACE_ASSIGN             <-  '(' _ PLACE _ ',' _ PLACE (_ ',' _ PLACE)* _ ','? _ ')' _ '=' _ EXPRESSION
                            /  '(' _ PLACE _ ',' _ ')' _ '=' _ EXPRESSION
  # An assignable location. Same postfix set as ASSIGNMENT's lvalue chain, but
  # anchored on IDENTIFIER rather than PRIMARY: PRIMARY would make every
  # pattern-position identifier speculatively try WHILE / IF / MATCH / … first.
  # With no postfix the node collapses to its lone IDENTIFIER child, which is
  # how both backends tell a plain name from a chain.
  PLACE                    <-  (AT_SELF AT_MEMBER / IDENTIFIER) (_h_ (ARGUMENTS / INDEX) / _ DOT)*
  # ASSIGN_OP captures the literal so eval_assignment can dispatch on
  # `=` (plain) vs the compound forms. `**=` precedes `*=` so the
  # alternation chooses the longer match, as `>>>=` precedes `>>=`. `??=` is
  # the nil-coalescing assign (`a ??= b` assigns only when `a` is nil; short-circuits b).
  ASSIGN_OP                <-  < '**=' / '??=' / '+=' / '-=' / '*=' / '/=' / '%=' / '@='
                                 / '&=' / '|=' / '^=' / '<<=' / '>>>=' / '>>=' / '=' >

  # C-style ternary: `c ? a : b`. Right-associative; sits just below
  # assignment and just above `??` (so `a ?? b ? c : d` is `(a ?? b) ? c : d`).
  # `??`/`?.`/`?[` are already consumed lower down, so a `?` reaching here is
  # the ternary; its `:` is consumed within this rule, never colliding with a
  # kwarg / dict `:`. With no `? :`, the single-child node optimizes to its
  # NIL_COALESCE operand, so non-ternary code is unaffected.
  CONDITIONAL              <-  NIL_COALESCE (_ '?' _ EXPRESSION _ ':' _ CONDITIONAL)?
  NIL_COALESCE             <-  LOGICAL_OR (_ '??' _ LOGICAL_OR)*
  LOGICAL_OR               <-  LOGICAL_AND (_ '||' _ LOGICAL_AND)*
  LOGICAL_AND              <-  CONDITION (_ '&&' _  CONDITION)*
  CONDITION                <-  IS_TEST / PIPE (_ CONDITION_OPERATOR _ PIPE)*
  # `a |> f(b)` is `(a).f(b)`: a call on what the left side answers, read as
  # a method and then a free function, as `.` reads it, but below every
  # arithmetic, bitwise and range operator and above the comparisons, so a
  # chain can go on after an operator (`x * 0.2 |> delay(0.3)`). The right
  # side is a name and its arguments, and may go on as a postfix chain; a
  # `|>` at the head of the next line continues the expression. desugar_pipes
  # (parser.h) builds the CALL; parse_for_format keeps the pipe.
  PIPE                     <-  BIT_OR (_ PIPE_OPERATOR _ PIPE_STEP)*
  PIPE_OPERATOR            <-  < '|>' >
  PIPE_STEP                <-  PIPE_MEMBER _h_ ARGUMENTS (_h_ (ARGUMENTS / INDEX) / _ SAFE_DOT / _ SAFE_INDEX / _ DOT / NONNULL)*
  PIPE_MEMBER              <-  IDENTIFIER  { ast_name: DOT }
  # `x is Long | Float` / `x !is Nil`: whether a value matches one of the type
  # patterns a `match` arm takes, as a Bool. It sits at the comparison level and
  # does not chain; parse_for_format keeps it for the formatter and
  # desugar_is_test (parser.h) reads it as the `match` it abbreviates. `is` is
  # contextual like `by`: after an operand on the same line, never a reserved
  # name. The `|`-free ladder below (parameter defaults) has no `is`; a default
  # that tests a type takes parentheses. IS_TYPES / IS_TYPE mirror ARM_PATTERN /
  # ARM_PRIMARY_PATTERN so the arm built from them is the shape a `match` has.
  IS_TEST                  <-  PIPE _h_ IS_OP _h_ IS_TYPES
  IS_OP                    <-  < '!is' / 'is' > !IdentChar
  IS_TYPES                 <-  IS_TYPE (_ '|' _ IS_TYPE)*  { ast_name: PATTERN }
  IS_TYPE                  <-  TYPE_PATTERN  { ast_name: PRIMARY_PATTERN }
  # Bitwise / shift levels (precedence: comparison < |> < | < ^ < & < shift
  # < additive). A single bit-OR `|` infix collides with the `|...|`
  # lambda delimiter under a stateless PEG, so parameter defaults parse
  # through the parallel bit-or-free ladder below (ND_*); a top-level `|`
  # inside a default therefore needs parentheses.
  BIT_OR                   <-  BIT_XOR (_h_ BIT_OR_OPERATOR _ BIT_XOR)*
  # No-bit-or ladder: identical to NIL_COALESCE..CONDITION but bottoming
  # out at BIT_XOR so a bare `|` closes the enclosing `|...|` instead of
  # parsing as bit-or. `{ ast_name }` makes each rung emit its normal tag
  # so the evaluator / JIT need no extra cases.
  ND_CONDITIONAL           <-  ND_NIL_COALESCE (_ '?' _ ND_EXPRESSION _ ':' _ ND_CONDITIONAL)?  { ast_name: CONDITIONAL }
  ND_NIL_COALESCE          <-  ND_LOGICAL_OR (_ '??' _ ND_LOGICAL_OR)*     { ast_name: NIL_COALESCE }
  ND_LOGICAL_OR            <-  ND_LOGICAL_AND (_ '||' _ ND_LOGICAL_AND)*   { ast_name: LOGICAL_OR }
  ND_LOGICAL_AND           <-  ND_CONDITION (_ '&&' _ ND_CONDITION)*       { ast_name: LOGICAL_AND }
  ND_CONDITION             <-  BIT_XOR (_ CONDITION_OPERATOR _ BIT_XOR)*   { ast_name: CONDITION }
  BIT_XOR                  <-  BIT_AND (_h_ BIT_XOR_OPERATOR _ BIT_AND)*
  BIT_AND                  <-  SHIFT (_h_ BIT_AND_OPERATOR _ SHIFT)*
  SHIFT                    <-  RANGE_EXPR (_h_ SHIFT_OPERATOR _ RANGE_EXPR)*
  RANGE_EXPR               <-  RANGE / ADDITIVE
  # A range value (`a..b`, `a..=b`, `a..`, `..b`, `..`), optionally stepped
  # (`0..10 by 2`). Either endpoint may be omitted (open-ended). `_h_` keeps
  # the whole range on one line so an open end (`2..`) can't swallow the
  # next statement. The bare `..` form collapses to a lone RANGE_OPERATOR
  # node (single child); eval and codegen treat that tag as a full range. A
  # plain expression with no operator falls through to ADDITIVE.
  RANGE                    <-  ADDITIVE _h_ RANGE_OPERATOR (_h_ ADDITIVE)? (_h_ BY_STEP)? / RANGE_OPERATOR (_h_ ADDITIVE)? (_h_ BY_STEP)?
  # `by` is contextual (not a reserved word): only recognized right after a
  # range's bounds, so it stays free to use as an ordinary identifier
  # elsewhere. Kept un-collapsed by the AstOptimizer (parser.h keep-list) so
  # RANGE's decoder can tell a step clause apart from an end bound
  # positionally instead of collapsing onto its lone ADDITIVE child.
  BY_STEP                  <-  'by' !IdentInitChar _h_ ADDITIVE
  # Container operations use method form: Set has `.union(b)` /
  # `.intersect(b)` / `.diff(b)` / `.sym_diff(b)`; Tuple has no
  # concat by design (multi-value returns + fixed records were the
  # primary use case). Numeric / Tensor types keep operators
  # (`+ - * / % ** @`). Set `|` used to be a binary operator here
  # but conflicted with the `|` lambda-close delimiter — routing
  # all four set ops through methods keeps the grammar stateless
  # and unambiguous.
  # Newline before `+`/`-` does NOT continue the current expression:
  # `let v = X` followed by a line starting with `-y` is two statements.
  # Continuation across newlines requires the operator at line end
  # (or wrapping in parentheses).
  ADDITIVE                 <-  MULTIPLICATIVE (_h_ ADDITIVE_OPERATOR _ MULTIPLICATIVE)*
  # `_h_` (no newline) before the operator matches ADDITIVE's rule
  # so `}\n@deco fn ...` is two statements (decorator on a fresh fn),
  # not a matmul continuation of the preceding expression.
  # A unary prefix binds tighter than `*` — `-a * b` is `(-a) * b`, as in C,
  # Python, Ruby and JavaScript — so the unary rungs sit below this one.
  MULTIPLICATIVE           <-  UNARY_PLUS (_h_ MULTIPLICATIVE_OPERATOR _ UNARY_PLUS)*
  UNARY_PLUS               <-  UNARY_PLUS_OPERATOR? UNARY_MINUS
  UNARY_MINUS              <-  UNARY_MINUS_OPERATOR? UNARY_NOT
  UNARY_NOT                <-  UNARY_NOT_OPERATOR? UNARY_BNOT
  # `**` still binds tighter than a unary prefix, so `-2 ** 2 == -4` the way
  # Python and Ruby have it.
  UNARY_BNOT               <-  UNARY_BNOT_OPERATOR? POWER
  # '**' RHS recurses through UNARY_PLUS so `2 ** -1` and `2 ** 3 ** 4`
  # both parse as in Python (unary prefix allowed, right-associative).
  POWER                    <-  CALL (_ POWER_OPERATOR _ UNARY_PLUS)?

  # Newline before `(` or `[` does NOT extend the previous expression
  # into a call/index — that line is a parenthesized expression or
  # array literal in its own right. `.` is unambiguous (cannot start
  # a statement) so cross-line method chaining still works:
  #   xs.map(...)
  #     .filter(...)   # OK
  # Postfix chain. SAFE_DOT (`?.`) and SAFE_INDEX (`?[...]`) are the
  # optional-chaining operators: a nil receiver short-circuits the whole
  # remaining chain to nil. NONNULL (`!!`) is the non-null assertion
  # (throws NilError on nil, else passes the value through). `?.` / `?[`
  # are matched before plain DOT / INDEX; none collide with `??` (that
  # needs `?` then `?`) or `!=` (that needs `!` then `=`).
  CALL                     <-  (AT_SELF AT_MEMBER / PRIMARY) (_h_ (ARGUMENTS / INDEX) / _ SAFE_DOT / _ SAFE_INDEX / _ DOT / NONNULL)*
  # `@name` is `self.name`: the head of a chain, a target, or a PLACE. It
  # builds the nodes `self.name` builds (an IDENTIFIER, then a DOT) with the
  # head's token `@`; desugar_self_sigil (parser.h) reads it as `self`, and
  # `culebra fmt` prints the sigil back. No whitespace is allowed between the
  # `@` and the name, and `@` alone is not `self`.
  AT_SELF                  <-  < '@' > &IdentInitChar  { ast_name: IDENTIFIER }
  AT_MEMBER                <-  IDENTIFIER  { ast_name: DOT }
  ARGUMENTS                <-  '(' _ ARG_LIST _ ')'
  ARG_LIST                 <-  (ARG_ITEM (_ ',' _ ARG_ITEM)* _ ','?)?
  ARG_ITEM                 <-  KWARG_SPLAT / ARG_SPLAT / KWARG / KWARG_SHORT / EXPRESSION
  KWARG_SPLAT              <-  '**' _ EXPRESSION
  # `f(a, *xs)` spreads what `[...xs]` takes (an Array, a Tuple, a Set) as
  # positional arguments. A positional argument like any other, it comes
  # before the keywords. The call site gathers every positional into one
  # Array and the keyword resolver spreads it (vm::Compiler's
  # compile_kwargs_call).
  ARG_SPLAT                <-  '*' !'*' _ EXPRESSION
  KWARG                    <-  IDENTIFIER _ ':' _ EXPRESSION
  # `f(x:)` is `f(x: x)`: a keyword argument named for the variable that holds
  # its value, the way the object `{x}` is `{x: x}`. Only a `:` that closes the
  # argument (`,` or `)` next) is the shorthand. desugar_kwarg_shorthand
  # (parser.h) gives it the value `x`; parse_for_format keeps it as written.
  KWARG_SHORT              <-  IDENTIFIER _ ':' &(_ (',' / ')'))
  INDEX                    <-  '[' _ EXPRESSION _ ']'
  SAFE_INDEX               <-  '?[' _ EXPRESSION _ ']'
  DOT                      <-  '.' _ IDENTIFIER
  SAFE_DOT                 <-  '?.' _ IDENTIFIER
  NONNULL                  <-  '!!'

  # An Array's element list; a TUPLE takes the same elements. SPREAD_ELEM
  # (`...expr`) splices an iterable's elements into the literal (`[...a, x]`).
  # It is kept by the AstOptimizer so it doesn't collapse to its inner
  # EXPRESSION.
  SEQUENCE                 <-  (SEQ_ELEM (_ ',' _ SEQ_ELEM)* _ ','?)?
  SEQ_ELEM                 <-  SPREAD_ELEM / EXPRESSION
  SPREAD_ELEM              <-  '...' _ EXPRESSION

  # Optional C++17-style init clause (`while mut i = 0; i < n { … }`): a
  # comma-separated list of declaration bindings scoped to the loop, split
  # from the condition by `;`. INIT_CLAUSE is kept by the AstOptimizer so its
  # presence is detectable as WHILE's first child (see view_while). Each
  # binding parses as ASSIGNMENT / DESTRUCTURE_ASSIGN; a shared static pass
  # rejects a bare (non let/mut) binding. No ambiguity: ASSIGNMENT requires an
  # assign op, so a plain `while cond { }` fails the init match and falls
  # through — the `;` is what selects the init form.
  # Optional trailing `nobreak { … }` clause (Python/Zig loop-else, no-break
  # semantics): the block runs when the loop finishes normally (condition
  # false / iterator exhausted), NOT when it exits via break / return / throw.
  # NOBREAK_CLAUSE wraps its BLOCK and is kept by the AstOptimizer so its
  # presence is a last-child tag test (see view_while / view_for). `nobreak` is
  # contextual: it is recognized only in this trailing position, so it stays a
  # valid identifier elsewhere (IDENTIFIER does not exclude keywords).
  # Optional leading loop label (`outer: for … { break outer }`): LOOP_LABEL is
  # a token rule, so it is a leaf the AstOptimizer never collapses and its
  # presence is a first-child tag test, ahead of INIT_CLAUSE (see view_while /
  # view_for). A label is contextual the way `nobreak` is — recognized only
  # immediately before `while` / `for`, so it stays a name everywhere else.
  WHILE                    <-  (LOOP_LABEL _ ':' _)? while _ (INIT_CLAUSE _ ';' _)? EXPRESSION _ BLOCK (_ NOBREAK_CLAUSE)?
  LOOP_LABEL               <-  < IdentInitChar IdentChar* >
  INIT_CLAUSE              <-  INIT_BINDING (_ ',' _ INIT_BINDING)*
  INIT_BINDING             <-  DESTRUCTURE_ASSIGN / ASSIGNMENT
  NOBREAK_CLAUSE           <-  nobreak _ BLOCK
  # The loop variable may be a destructuring pattern. Bare comma-separated
  # targets `for k, v in obj` are sugar for a parenthesized tuple pattern
  # `for (k, v) in obj`. FOR_BINDING keeps its own node name (not
  # TUPLE_PATTERN's — a single-element tuple pattern `(a,)` is a real
  # TUPLE_PATTERN that must stay un-collapsed, so the two names can't be
  # shared): the AST optimizer collapses FOR_BINDING to its lone child when
  # there is only one target (so `for x in xs` binds a single name), and
  # keeps it as a FOR_BINDING node for two-or-more. The pattern matcher in
  # both backends treats FOR_BINDING identically to TUPLE_PATTERN.
  FOR                      <-  (LOOP_LABEL _ ':' _)? for _ FOR_BINDING _ in _ EXPRESSION _ BLOCK (_ NOBREAK_CLAUSE)?
  FOR_BINDING              <-  FOR_PAT (_ ',' _ FOR_PAT)*
  FOR_PAT                  <-  TUPLE_PATTERN / ARRAY_PATTERN / OBJECT_PATTERN / IDENTIFIER
  # An optional init clause (`if mut x = f(); x > 0 { … }`, C++17-style) scopes
  # its bindings to the whole if / else-if / else chain. Same INIT_CLAUSE as
  # WHILE; kept by the AstOptimizer so it is detectable as IF's first child,
  # which shifts the cond/block pairing by one (see view_if).
  IF                       <-  if _ (INIT_CLAUSE _ ';' _)? EXPRESSION _ BLOCK (_ else _ if _ EXPRESSION _ BLOCK)* (_ else _ BLOCK)?

  # An optional init clause (`match mut x = f(); x { … }`, C++17-style) scopes
  # its bindings to the subject and every arm. Same INIT_CLAUSE as WHILE / IF;
  # kept by the AstOptimizer so it is detectable as MATCH's first child, which
  # shifts the subject/arms pairing by one (see view_match).
  MATCH                    <-  match _ (INIT_CLAUSE _ ';' _)? EXPRESSION _ '{' _ MATCH_ARMS _ '}'
  MATCH_ARMS               <-  (MATCH_ARM (_ ',' _ MATCH_ARM)* _ ','?)?
  # Arm body: a single EXPRESSION, or a brace BLOCK for multi-statement arms
  # (`=> { stmt; expr }`, Rust-style; the arm yields the block's last value).
  # EXPRESSION is tried first so object/set literals keep their meaning.
  MATCH_ARM                <-  ARM_PATTERN (_ GUARD)? _ '=>' _ (EXPRESSION / BLOCK)
  GUARD                    <-  if _ EXPRESSION

  # Subjectless multi-way conditional (Elixir `cond` / Kotlin argless `when`):
  # `cond { test => expr, ..., _ => default }`. The first arm whose test is
  # truthy yields its body; `_` (WILDCARD) is the always-match default. No
  # subject, so the grammar never collides with `match EXPRESSION { … }`.
  # At least one arm is required: an empty `cond {}` would only ever yield nil,
  # and allowing it would swallow `if cond {}` when `cond` is an identifier.
  COND                     <-  cond _ '{' _ COND_ARM (_ ',' _ COND_ARM)* _ ','? _ '}'
  COND_ARM                 <-  (WILDCARD / EXPRESSION) _ '=>' _ (EXPRESSION / BLOCK)

  PATTERN                  <-  PRIMARY_PATTERN (_ '|' _ PRIMARY_PATTERN)*
  PRIMARY_PATTERN          <-  WILDCARD / CTOR_PATTERN / TYPED_IDENT / NIL / BOOLEAN / RANGE_PATTERN / NUMBER_PATTERN / STRING / RAW_STRING / INTERPOLATED_STRING /
                               ARRAY_PATTERN / OBJECT_PATTERN / TUPLE_PATTERN / IDENTIFIER
  # A numeric interval (`0..10`, `..0.01`, `1..=9`, `5..`, `-2.5..=-0.5`):
  # RANGE's shape over literal bounds, with no `by` and no bare `..`. Tried
  # before NUMBER_PATTERN, whose literal is its start. It always keeps two or
  # more children, so decode_range_layout reads it as it reads a RANGE.
  RANGE_PATTERN            <-  NUMBER_PATTERN _h_ RANGE_OPERATOR (_h_ NUMBER_PATTERN)? / RANGE_OPERATOR _h_ NUMBER_PATTERN
  # A numeric literal, optionally negated: the negated form is the
  # UNARY_MINUS node literal_scalar folds, the bare one collapses to its
  # FLOAT / NUMBER.
  NUMBER_PATTERN           <-  UNARY_MINUS_OPERATOR? (FLOAT / NUMBER)  { ast_name: UNARY_MINUS }
  WILDCARD                 <-  '_' !IdentChar
  # Enum constructor pattern: `Ok(x)`, `Result.Ok(x)`, `Pair(a, b)`.
  # The ctor path (variant name, optionally `Enum.Variant`) is the
  # captured token; the children are the positional payload sub-patterns
  # matched against the instance's `_0.._n` fields. Nullary variants are
  # matched with the plain type pattern (`_: None`), so no parens form.
  CTOR_PATTERN             <-  CTOR_PATH _ '(' _ (PATTERN (_ ',' _ PATTERN)* _ ','?)? _ ')'
  CTOR_PATH                <-  < IdentInitChar IdentChar* ( '.' IdentInitChar IdentChar* )? >
  TYPED_IDENT              <-  IDENTIFIER _ TYPE_ANNOTATION

  ARRAY_PATTERN            <-  '[' _ (ARRAY_PAT_ELEM (_ ',' _ ARRAY_PAT_ELEM)* _ ','?)? _ ']'
  ARRAY_PAT_ELEM           <-  REST_PATTERN / PATTERN
  REST_PATTERN             <-  '...' _ IDENTIFIER

  # OBJECT_PAT_ENTRY: either `key: PATTERN` (value match / nested) or
  # a bare identifier (shorthand for `name: name`).
  # `...rest` (the REST_PATTERN an array pattern has) comes last and binds the
  # keys no entry named, as a new Object.
  # `{*}` takes every member of a namespace (`let {*} = Synth`): the parse
  # desugars it to the pattern naming them all (desugar_wildcard_imports).
  OBJECT_PATTERN           <-  '{' _ (((OBJECT_PAT_ENTRY _ ',' _)* REST_PATTERN / OBJECT_PAT_ENTRY (_ ',' _ OBJECT_PAT_ENTRY)*) _ ','?)? _ '}'
                            /  '{' _ WILDCARD_PATTERN _ '}'
  WILDCARD_PATTERN         <-  '*'
  OBJECT_PAT_ENTRY         <-  IDENTIFIER _ ':' _ PATTERN
                            /  IDENTIFIER

  # Tuple pattern: at least one comma, optional trailing comma. No
  # rest pattern (Tuple is fixed-arity). Mirrors the TUPLE literal.
  # The alternatives share a consuming prefix, so PATTERN is parsed twice at
  # the same offset — affordable only because peglib memoizes across such a
  # prefix; without that, nested parens cost 2^depth (ARM_TUPLE_PATTERN,
  # TUPLE, SET and PLACE_ASSIGN have the same shape).
  # tests/parse_depth_test.sh catches it.
  TUPLE_PATTERN            <-  '(' _ PATTERN _ ',' _ PATTERN (_ ',' _ PATTERN)* _ ','? _ ')'
                            /  '(' _ PATTERN _ ',' _ ')'

  # A pattern that tests a value rather than declaring names (a `match` arm,
  # a `catch` clause):
  # the PATTERN family over again, with one leaf more. There a bare name that
  # starts as a type name does is one — `Dog`, `Shape.Point`, `Long?` — and
  # binds nothing, where PATTERN's own leaves bind every name they hold
  # (`let [N, M] = pair`). `{ ast_name }` makes each rung emit the tag of the
  # rule it mirrors, so a consumer sees one shape and the one new leaf.
  ARM_PATTERN              <-  ARM_PRIMARY_PATTERN (_ '|' _ ARM_PRIMARY_PATTERN)*  { ast_name: PATTERN }
  ARM_PRIMARY_PATTERN      <-  WILDCARD / ARM_CTOR_PATTERN / TYPED_IDENT / NIL / BOOLEAN / RANGE_PATTERN / NUMBER_PATTERN / STRING / RAW_STRING / INTERPOLATED_STRING /
                               ARM_ARRAY_PATTERN / ARM_OBJECT_PATTERN / ARM_TUPLE_PATTERN / TYPE_PATTERN / IDENTIFIER  { ast_name: PRIMARY_PATTERN }
  TYPE_PATTERN             <-  < TYPE_NAME >
  ARM_CTOR_PATTERN         <-  CTOR_PATH _ '(' _ (ARM_PATTERN (_ ',' _ ARM_PATTERN)* _ ','?)? _ ')'  { ast_name: CTOR_PATTERN }
  ARM_ARRAY_PATTERN        <-  '[' _ (ARM_ARRAY_PAT_ELEM (_ ',' _ ARM_ARRAY_PAT_ELEM)* _ ','?)? _ ']'  { ast_name: ARRAY_PATTERN }
  ARM_ARRAY_PAT_ELEM       <-  REST_PATTERN / ARM_PATTERN  { ast_name: ARRAY_PAT_ELEM }
  ARM_OBJECT_PATTERN       <-  '{' _ (((ARM_OBJECT_PAT_ENTRY _ ',' _)* REST_PATTERN / ARM_OBJECT_PAT_ENTRY (_ ',' _ ARM_OBJECT_PAT_ENTRY)*) _ ','?)? _ '}'  { ast_name: OBJECT_PATTERN }
  ARM_OBJECT_PAT_ENTRY     <-  IDENTIFIER _ ':' _ ARM_PATTERN
                            /  IDENTIFIER  { ast_name: OBJECT_PAT_ENTRY }
  ARM_TUPLE_PATTERN        <-  '(' _ ARM_PATTERN _ ',' _ ARM_PATTERN (_ ',' _ ARM_PATTERN)* _ ','? _ ')'
                            /  '(' _ ARM_PATTERN _ ',' _ ')'  { ast_name: TUPLE_PATTERN }

  PRIMARY                  <-  WHILE / FOR / IF / MATCH / COND / HANDLE / PERFORM / RETURN / THROW / BREAK / CONTINUE / FUNCTION / LAMBDA / OBJECT / SET / ARRAY / NIL / BOOLEAN / FLOAT / NUMBER / REGEX_LIT / IDENTIFIER /
                               TRIPLE_STRING / STRING / RAW_STRING / INTERPOLATED_STRING / TUPLE / '(' _ EXPRESSION _ ')'

  # `perform op(args)` invokes an effect operation; it is an expression
  # whose value is what the handler resumes with. `handle { body } with
  # op(resume) { … }` runs `body` under a dynamically-scoped handler for
  # `op`; `resume` is the one-shot continuation. One handle may carry several
  # clauses, each introduced by its own `with` (`handle { … } with get(r) { … }
  # with put(v, r) { … }`) — the leading `with` keyword disambiguates a clause
  # from a following statement. Both are lowered at parse time
  # (effects_transform.h) — no backend-specific runtime.
  # An optional `with return(v) { … }` clause maps the handled computation's
  # normal-completion value; a clause that aborts (never resumes) is not
  # wrapped by it.
  PERFORM                  <-  perform _sp_ IDENTIFIER _ ARGUMENTS
  HANDLE                   <-  handle _ BLOCK (_ with _ (RETURN_CLAUSE / HANDLE_CLAUSE))+
  RETURN_CLAUSE            <-  return _ PARAMETERS _ BLOCK
  HANDLE_CLAUSE            <-  IDENTIFIER _ PARAMETERS _ BLOCK
  # The comma makes the Tuple, so a lone spread needs one too: `(...xs,)`.
  TUPLE                    <-  '(' _ SEQ_ELEM _ ',' _ SEQ_ELEM (_ ',' _ SEQ_ELEM)* _ ','? _ ')'
                            /  '(' _ SEQ_ELEM _ ',' _ ')'
  SET                      <-  '{' _ EXPRESSION _ ',' _ EXPRESSION (_ ',' _ EXPRESSION)* _ ','? _ '}'
                            /  '{' _ EXPRESSION _ ',' _ '}'

  FUNCTION                 <-  fn _ PARAMETERS (_ RETURN_TYPE)? _ BLOCK
  # Lambda sugar: `|x, y| expr` desugars to `fn (x, y) expr`. The body is
  # a single EXPRESSION by default; `|x, y| { ... }` is also accepted for
  # multiple statements / intermediate `let` / side effects. EXPRESSION is
  # tried first so a brace body that IS a valid expression keeps its old
  # meaning — `|x| {}` an empty OBJECT, `|x| {a: x}` an OBJECT — since
  # PRIMARY's OBJECT alt fails to consume something like `z = 10; ...`
  # (no `,`/`}` follows the first shorthand property), only then does the
  # BLOCK alternative take over.
  # `if` / `while` / `for` / `match` / `try` are themselves expressions,
  # so they work as the body: `|x| if x < 0 { -x } else { x }`.
  LAMBDA                   <-  LAMBDA_PARAMS _ (EXPRESSION / BLOCK)
  LAMBDA_PARAMS            <-  '|' _ (PARAMETER (_ ',' _ PARAMETER)* _ ','?)? _ '|'
  PARAMETERS               <-  '(' _ (PARAMETER (_ ',' _ PARAMETER)* _ ','?)? _ ')'
  # A parameter may be a destructuring pattern — `fn ({a, b})`,
  # `fn ([x, y])`, `|(k, v)| …` — which binds the pattern's names from
  # the matching argument (desugared to a synthetic param + a destructure
  # at the function body's entry).
  # A field parameter (`new(@x, @y: T = v, @z?)`) is a `new` parameter that
  # also stores into the field of its name. It keeps the ordinary layout
  # — the mark at [0] where MUTABLE sits, the name at [1] — so every
  # reader of a parameter's name finds it in the same place; FIELD_OPTIONAL
  # at [2] carries the `?` (or nothing) and shifts the annotation to [3].
  PARAMETER                <-  KWARGS_REST / ARGS_REST / KW_ONLY_SEP / OBJECT_PATTERN / ARRAY_PATTERN / TUPLE_PATTERN / FIELD_MARK IDENTIFIER FIELD_OPTIONAL (_ TYPE_ANNOTATION)? (_ '=' _ DEFAULT_VALUE)? / MUTABLE _ IDENTIFIER (_ TYPE_ANNOTATION)? (_ '=' _ DEFAULT_VALUE)?
  FIELD_MARK               <-  < '@' >
  FIELD_OPTIONAL           <-  < '?'? >
  KW_ONLY_SEP              <-  '*' !'*'
  ARGS_REST                <-  '*' _ < IdentInitChar IdentChar* >
  KWARGS_REST              <-  '**' _ < IdentInitChar IdentChar* >
  DEFAULT_VALUE            <-  ND_EXPRESSION

  # TYPE_NAME = single type, optionally `Enum.Variant`-qualified (the one
  # dot names an enum's variant) and optionally Generic, with an optional
  # trailing `?` (the `T?` = `T | Nil` Optional sugar). TYPE_REF wraps
  # Union alternation around a TYPE_ATOM so `Array<Long | Float>` and the
  # outer `Long | Float` use one shared definition. A TYPE_ATOM is either a
  # plain TYPE_NAME or a function type `fn(P, ...) -> R` (FN_TYPE); the
  # return is a single TYPE_ATOM (a top-level `|` after `->` belongs to the
  # surrounding Union, so `fn(A) -> B | C` parses as `(fn(A) -> B) | C`).
  # Captured verbatim into the surrounding TYPE_ANNOTATION / RETURN_TYPE
  # token — whitespace and the `?` sugar are canonicalized later by
  # canonicalize_type_annotation.
  FN_TYPE                  <-  fn _sp_ '(' _sp_ ( TYPE_REF ( _sp_ ',' _sp_ TYPE_REF )* )? _sp_ ')' _sp_ '->' _sp_ TYPE_ATOM
  TYPE_ATOM                <-  FN_TYPE / TYPE_NAME
  TYPE_NAME                <-  [A-Z] [a-zA-Z_0-9]* ( '.' [A-Z] [a-zA-Z_0-9]* )? ( _sp_ '<' _sp_ TYPE_ARG ( _sp_ ',' _sp_ TYPE_ARG )* _sp_ '>' )? '?'?
  TYPE_ARG                 <-  TYPE_REF / [0-9]+
  TYPE_REF                 <-  TYPE_ATOM ( _sp_ '|' _sp_ TYPE_ATOM )*
  TYPE_ANNOTATION          <-  ':' _ < TYPE_REF >
  RETURN_TYPE              <-  '->' _ < TYPE_REF >

  BLOCK                    <-  '{' _ STATEMENTS _ '}'

  CONDITION_OPERATOR       <-  '==' / '!=' / '<=' / '<' / '>=' / '>'
  RANGE_OPERATOR           <-  < '..=' / '..' >
  ADDITIVE_OPERATOR        <-  [-+]
  UNARY_PLUS_OPERATOR      <-  '+'
  UNARY_MINUS_OPERATOR     <-  '-'
  UNARY_NOT_OPERATOR       <-  '!'
  UNARY_BNOT_OPERATOR      <-  '~'
  # `!'|'` so the first `|` of `||` (logical-or) isn't taken as bit-or.
  BIT_OR_OPERATOR          <-  < '|' !'|' !'>' >
  BIT_XOR_OPERATOR         <-  < '^' >
  BIT_AND_OPERATOR         <-  < '&' >
  SHIFT_OPERATOR           <-  < '<<' / '>>>' / '>>' >
  # '*' negative-lookahead avoids chewing the first '*' of '**' when a
  # left-over arithmetic chain hands back to MULTIPLICATIVE.
  # '@' is matrix-multiply (PEP 465) and shares multiplicative precedence.
  MULTIPLICATIVE_OPERATOR  <-  '*' !'*' / [/%@]
  POWER_OPERATOR           <-  '**'

  LET                      <-  K('let')?
  MUTABLE                  <-  K('mut')?

  IDENTIFIER               <-  < IdentInitChar IdentChar* >

  # A member is either a `...spread` or a key/value property. SPREAD_ELEM
  # is a direct OBJECT child (kept by the optimizer) so eval sees it
  # uncollapsed — same shape as array SEQ_ELEM.
  OBJECT                   <-  '{' _ ((SPREAD_ELEM / OBJECT_PROPERTY) (_ ',' _ (SPREAD_ELEM / OBJECT_PROPERTY))* _ ','?)? _ '}'
  OBJECT_PROPERTY          <-  MUTABLE _ (STRING / RAW_STRING / INTERPOLATED_STRING / FLOAT / NUMBER / NIL / BOOLEAN / TUPLE) _ ':' _ EXPRESSION
                            /  MUTABLE _ IDENTIFIER (_ ':' _ EXPRESSION)?

  # The trailing `(n[, default])` / `(rows, cols)` shape suffix binds with
  # horizontal space only (`_h_`, like the postfix chain in ASSIGNMENT /
  # POSTFIX): with `_` it crossed newlines, so a statement ending in an array
  # literal swallowed the next line's parenthesized statement as its shape
  # (`mut q = [1, 2]` followed by `(a, b) = (b, a)` silently assigned to the
  # shaped array instead of swapping).
  ARRAY                    <-  '[' _ SEQUENCE _ ']' (_h_ '(' _ EXPRESSION (_ ',' _ EXPRESSION)? _ ')')?

  NIL                      <-  K('nil')
  BOOLEAN                  <-  K('true' / 'false')

  # Float literals. Either (a) integer part followed by a dot and
  # fractional digits, with an optional exponent, or (b) integer part
  # followed directly by an exponent. A trailing-dot form (e.g. `1.`)
  # is intentionally *not* accepted so that `1.foo` stays unambiguous.
  FLOAT                    <-  < DecDigits '.' DecDigits ([eE] [-+]? DecDigits)?
                              / DecDigits [eE] [-+]? DecDigits >
  # Integer literal: hex `0x` / octal `0o` / binary `0b` radix prefixes,
  # or plain decimal. Radix forms precede the decimal alt so `0x1f`
  # isn't split into `0` + `x1f`. FLOAT is tried before NUMBER, so a
  # leading-`0` decimal that is really a float (`0.5`) still wins.
  NUMBER                   <-  < '0' [xX] HexDigits / '0' [oO] OctDigits / '0' [bB] BinDigits / DecDigits >
  # A run of digits may hold single `_` separators between digits
  # (`1_000_000`, `0xFF_FF`, `3.141_592`); the token keeps them and the
  # literal's value ignores them (shared.h parse_integer_literal / parse_float_literal).
  DecDigits                <-  [0-9]+ ('_' [0-9]+)*
  HexDigits                <-  [0-9a-fA-F]+ ('_' [0-9a-fA-F]+)*
  OctDigits                <-  [0-7]+ ('_' [0-7]+)*
  BinDigits                <-  [01]+ ('_' [01]+)*
  STRING                   <-  ['] < (!['] .)* > [']
  # Backtick raw string (Go-style): every byte verbatim between backticks
  # — no escapes, no interpolation, multi-line. Unlike `'...'` it may hold
  # `'`, `"`, and `{`; the only inexpressible byte is a backtick itself.
  # Emits the same AST tag as STRING so the backends treat it identically
  # (raw token, no decode).
  RAW_STRING               <-  '`' < (!'`' .)* > '`'                     { ast_name: STRING }

  # `{expr}` embeds an expression; `{expr:spec}` adds a std::format-style
  # format spec (`{x:.2f}`, `{n:05}`, `{n:x}`, `{s:>10}`). INTERP_EXPR
  # collapses to the bare EXPRESSION when no spec is present.
  #
  # A spec is a sequence of literal chunks and nested `{expr}` fields, so a
  # width or precision can be computed (`{s:>{w}}`, `{x:.{p}f}`). A field's
  # value is spliced into the spec as decimal text before the spec is
  # applied. The nested `{...}` is consumed by SPEC_ARG, which is what
  # leaves the outer `}` to close INTERP_EXPR.
  INTERPOLATED_STRING      <-  '"' (INTERP_EXPR / INTERPOLATED_CONTENT)* '"'
  INTERP_EXPR              <-  '{' _ EXPRESSION (_ ':' FORMAT_SPEC)? _ '}'
  FORMAT_SPEC              <-  (SPEC_ARG / SPEC_TEXT)*
  SPEC_ARG                 <-  '{' _ EXPRESSION _ '}'
  SPEC_TEXT                <-  < (![{}] .)+ >
  # Inside interpolated strings, '\X' is one logical character: the parser
  # keeps both bytes in the captured token and the runtime decoder turns
  # recognized escapes (\n \r \t \\ \" \{ \xHH \uXXXX \UXXXXXXXX) into their
  # byte values. This also lets '\"' and '\{' appear inside the content
  # without prematurely closing the string or starting an interpolation.
  # Neither `\u`/`\U` nor `\x` carries braces, so they need no special
  # grammar case — the generic '\\' . alternative consumes the introducer
  # and the fixed hex digits fall through as ordinary content chars. The
  # decoder validates digit count/range; the grammar just delimits the token.
  INTERPOLATED_CONTENT     <-  ('\\' . / !["{\\] .)+

  # Triple-quoted `"""..."""`: multi-line, interpolated like `"..."` but
  # single/double quotes need no escaping (only `"""` closes). Ideal for
  # embedded LLM prompts. Reuses INTERP_EXPR; TRIPLE_CONTENT stops at
  # `"""` or `{` and still decodes `\X` escapes (use `\{` for a literal
  # brace). Tried before `"` in PRIMARY so `"""` isn't read as `""` + `"`.
  # Swift-style block form (opening `"""` followed by a newline) strips the
  # leading/trailing newline and dedents by the closing delimiter's indent —
  # see normalize_triple_pieces (shared by interp + JIT, so it can't diverge).
  TRIPLE_STRING            <-  '"""' (INTERP_EXPR / TRIPLE_CONTENT)* '"""'
  TRIPLE_CONTENT           <-  ('\\' . / !('"""' / '{' / '\\') .)+

  # Regex literal: `re'...'` / `re"..."` / `` re`...` ``. The body is RAW — no
  # escape decoding — regardless of which quote delimits it, so regex
  # metacharacters, `\d`/`\w`, and `{n}` quantifiers all pass through verbatim
  # (the `re` prefix overrides the usual escape handling of `"..."`). The one
  # exception is `${expr}` interpolation: it uses `$`, not the bare `{` of
  # `"..."`, precisely because `{n}` is a quantifier here — `${...}` cannot
  # collide with one (a `$` anchor is never quantified in practice). A literal
  # `$` before a `{` is written `\$` (the regex escape for a literal dollar),
  # which also suppresses interpolation. After parsing, a REGEX_LIT is
  # desugared to `Regex.compile(<pattern>, <flags>)`, where `<pattern>` is a
  # raw STRING when there is no interpolation, or a `+`-concatenation of raw
  # STRINGs and `Regex.interp(expr)` calls when there is — so both backends
  # reuse the existing Regex machinery (see desugar in parser.h). `re` not
  # followed by a quote falls through to IDENTIFIER, so `re` stays a name.
  REGEX_LIT                <-  're' REGEX_BODY REGEX_FLAGS
  REGEX_BODY               <-  ['] (REGEX_INTERP / REGEX_CONTENT_SQ)* [']
                            /  '"' (REGEX_INTERP / REGEX_CONTENT_DQ)* '"'
                            /  '`' (REGEX_INTERP / REGEX_CONTENT_BT)* '`'
  REGEX_INTERP             <-  '${' _ EXPRESSION _ '}'
  REGEX_CONTENT_SQ         <-  < ('\\$' / !['] !'${' .)+ >                { ast_name: REGEX_CONTENT }
  REGEX_CONTENT_DQ         <-  < ('\\$' / !'"' !'${' .)+ >                { ast_name: REGEX_CONTENT }
  REGEX_CONTENT_BT         <-  < ('\\$' / !'`' !'${' .)+ >                { ast_name: REGEX_CONTENT }
  REGEX_FLAGS              <-  < [ims]* >

  ~class                   <-  K('class')
  ~debugger                <-  K('debugger')
  ~while                   <-  K('while')
  ~for                     <-  K('for')
  ~in                      <-  K('in')
  ~if                      <-  K('if')
  ~unless                  <-  K('unless')
  ~else                    <-  K('else')
  ~fn                      <-  K('fn')
  ~return                  <-  K('return')
  ~yield                   <-  K('yield')
  ~match                   <-  K('match')
  ~cond                    <-  K('cond')
  ~throw                   <-  K('throw')
  ~try                     <-  K('try')
  ~catch                   <-  K('catch')
  ~break                   <-  K('break')
  ~continue                <-  K('continue')
  ~nobreak                 <-  K('nobreak')
  ~defer                   <-  K('defer')
  ~import                  <-  K('import')
  ~export                  <-  K('export')
  ~from                    <-  K('from')
  ~trait                   <-  K('trait')
  ~enum                    <-  K('enum')
  ~effect                  <-  K('effect')
  ~perform                 <-  K('perform')
  ~handle                  <-  K('handle')
  ~with                    <-  K('with')

  ~_                       <-  (WhiteSpace / _EndOfLine)*
  ~_sp_                    <-  _SpaceChar*
  ~_h_                     <-  (_SpaceChar / _BlockComment)*
  ~_nl_                    <-  _LineComment? _EndOfLine

  WhiteSpace               <-  _SpaceChar / Comment
  Comment                  <-  _BlockComment / _LineComment

  # The leading underscore keeps these four out of a syntax error's
  # `expecting` list (peglib leaves out a rule so named): whitespace and a
  # comment's opener may follow almost anything, so they are never what was
  # missing. A block comment's closer can be, so it has a rule of its own.
  _SpaceChar               <-  ' ' / '\t'
  # LF only: parse() normalizes a CRLF source and rejects a bare carriage
  # return before the grammar sees a byte of it (parser.h).
  _EndOfLine               <-  '\n'
  IdentInitChar            <-  [a-zA-Z_]
  IdentChar                <-  [a-zA-Z0-9_]
  _BlockComment            <-  '/*' (!BlockCommentEnd .)* BlockCommentEnd
  BlockCommentEnd          <-  '*/'
  _LineComment             <-  ('#' / '//') (!_EndOfLine .)* &(_EndOfLine / !.)

  K(S)                     <-  < S > !IdentInitChar # Keyward Macro
)";

}  // namespace culebra
