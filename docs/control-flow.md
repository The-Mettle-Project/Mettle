# Control flow

Branching, looping, matching, and the statements that run on the way out of a
scope. Every branching form also gives a value; [Values](#values) has the rules.

## if

```mettle
if (n < 0) {
  return 0;
} else if (n == 0) {
  return 1;
} else {
  return n;
}
```

The parentheses are optional when a braced body follows, and the same goes for
`while`, `switch` and `match`:

```mettle
if n < 0 {
  return 0;
}
```

The condition is a `bool`. Comparison and the logical operators produce one,
and an integer converts to one, with any nonzero value counting as `true`.

## while

```mettle
var i: int32 = 0;
while i < 5 {
  total = total + i;
  i = i + 1;
}
```

## Values

`if`, `match`, `switch`, a block and a loop all work anywhere an expression
does. A block's value is its last expression, written with no `;`:

```mettle
var size = if (n < 16) { 16 } else { n * 2 };

var name = switch (code) {
  case 1: "one",
  case 2..4: "a few",
  default: "many",
};

var area = match (s) {
  case Circle(r): 3.0 * r * r,
  case Rect(w, h): (float64)(w * h),
  case Empty: 0.0,
};

var squared = {
  var t = next();
  t * t
};
```

A `;` after the last expression drops the value, and the compiler says so if
something needed it.

An arm with one expression needs no braces, so `if (a > b) a else b` is the
short form. Braces are required when the condition has no parentheses.

An `if` used as a value needs an `else`, and a `switch` needs a `default`. A
`match` must cover every variant, as it always does.

An arm can leave instead of giving a value, with `return`, `break`, `continue`
or a call to a [`@noreturn`](declarations.md#decorators) function:

```mettle
var v = match (read_config()) {
  case Ok(c): c,
  case Err(e): return Err(e),
};
```

### The type of a value

When the value goes somewhere with a type, each arm converts to that type the
way an initializer does:

```mettle
var wide: int64 = if (big) { x } else { 0 };
var point: Point = if (flip) { { x: 1, y: 2 } } else { { x: 2, y: 1 } };
```

With no type to go to, the arms must agree. A bare number takes the type of the
arm beside it. Two different types are an error, and a cast settles it:

```text
error[E0003]: The branches of this 'if' give different types, 'int32' and
'int64'; cast one so they agree
```

Refinements hold through arms. Each arm is proved on its own, so
`var p: Positive = if (c) { -1 } else { 2 };` fails on the `-1`.

### Constants

A `const` or a global may use `if` or `switch` when its conditions are
constants. The compiler picks the arm and sees only that value:

```mettle
const SLOTS: int32 = if (WIDE) { 64 } else { 16 };
var table: int32[SLOTS];
```

### Functions

A function's last expression is its return value:

```mettle
fn abs(x: int32) -> int32 {
  if (x < 0) { -x } else { x }
}
```

This compiles to the same code as writing `return` in each arm. `return` still
works everywhere, and the two mix freely. A function with a result that can
reach its closing brace without either one is an error.

`main` has one exception. A last call in `main` leaves the exit status alone,
because programs have always ended that way. If the call returns a value that
could have been the status, the compiler warns:

```text
warning[E0003]: main drops the value of its last call; write 'return' to make
it the exit status, or add ';' to say it is dropped
```

### Order

Operands run left to right, and an arm that writes a variable counts. In
`x + if (x == 1) { x = 10; 5 } else { 6 }` with `x` at 1, the left `x` is read
first, so the sum is 6.

## Loops as values

`break` can carry a value out of its loop. `else` runs when the loop ends with
no `break`, and gives the value for that path:

```mettle
var at = for i in 0..n {
  if (xs[i] == want) { break i; }
} else {
  -1
};
```

A `while (true)` has no other way out, so it needs no `else`:

```mettle
var line = while (true) {
  var candidate = next_record();
  if (candidate.length > 0) { break candidate; }
};
```

`else` also works on a plain loop that gives no value:

```mettle
for i in 0..n {
  if (xs[i] == want) { found(i); break; }
} else {
  missing();
}
```

Inside a `switch` in a loop, a bare `break` leaves the `switch`, and `break`
with a value leaves the loop.

A label names which loop `break` means, and the value comes after it. A block
can carry a label too, which gives it an early way out:

```mettle
var hit = outer: for i in 0..h {
  for j in 0..w {
    if (grid[i][j] == want) { break outer i * w + j; }
  }
} else {
  -1
};

var r = checked: {
  if (n < 0) { break checked -1; }
  n * 2
};
```

A name after `break` is a label when a loop or block by that name is in scope,
and otherwise a value.

## for over a range

`for i in lo..hi` counts from `lo` up to but not including `hi`. The counter
is the only binding in the language that takes its type from its surroundings.
`0..n` takes the type of `n`, or `int32` when `n` is narrower than that:

```mettle
for i in 0..5 {
  total = total + a[i];
}
```

Write the type when you want a different one:

```mettle
for i: int64 in 0..n {
  sum = sum + a[i];
}
```

The bounds are evaluated once, before the first iteration.

## for over a string

`for c in s` walks the bytes of a `string`, binding each as a `char`:

```mettle
var s: string = "hello";
for c in s {
  print("{c}");
}
```

The subject is evaluated once, so `for c in read_line(buf, 256, f)` reads one
line and then walks it.

## break and continue

`break` leaves the innermost loop. `continue` starts its next iteration.

A loop may carry a label, and then `break` and `continue` can name which loop
they mean:

```mettle
outer: for i in 0..3 {
  for j in 0..3 {
    if (j == 2) { continue outer; }
    if (i == 2) { break outer; }
    println("{i},{j}");
  }
}
```

```text
0,0
0,1
1,0
1,1
```

## switch

`switch` branches on an integer. Each `case` takes a constant and a body, and
`default` catches the rest.

A case ends where the next one begins:

```mettle
switch (code) {
  case 1: { println("one"); }
  case 2: { println("two"); }
  default: { println("other"); }
}
```

With `code` set to 1 that prints `one` and nothing else.

A case with no body of its own continues into the next one, which is how
several values share a body:

```mettle
switch (code) {
  case 1:
  case 2: { println("one or two"); }
  default: { println("other"); }
}
```

A comma list says the same in one line, and each entry may be a range:

```mettle
switch (code) {
  case 1, 2, 10..12: { println("small"); }
  default: { println("other"); }
}
```

`fallthrough;` asks a case that does have a body to continue into the next one
as well. It may sit anywhere in the case, including inside an `if`, and the
case it names is the one written next, whatever the value that case tests:

```mettle
switch (code) {
  case 1: { println("one"); fallthrough; }
  case 2: { println("also two"); }
  default: { println("other"); }
}
```

The last case has nothing after it, so `fallthrough` there is an error.

A plain enum is 8 bytes and does not decay to an integer, so cast it first:

```mettle
enum Color { Red = 1, Green = 2, Blue = 3 }
```

```mettle
switch ((int32)c) {
  case 1: { println("red"); }
  case 2: { println("green"); }
  default: { println("other"); }
}
```

## match

`match` reads a tagged enum. Each `case` names a variant, binds its values,
and takes a body, in braces or as one statement:

```mettle
enum Shape {
  Circle(float64),
  Rect(int32, int32),
  Empty
}
```

```mettle
match (s) {
  case Circle(r): { return 3.0 * r * r; }
  case Rect(w, h): { return (float64)(w * h); }
  case Empty: { return 0.0; }
}
```

A case binds one name per value the variant carries, and `_` skips one:
`case Rect(_, h)`. A different count is an error:

```text
error[E0003]: Variant 'Rect' carries 2 values, and this pattern binds 1
```

Every variant must have a case, or the match must end with `default`. Leaving
one out fails the build, so adding a variant later shows you every place that
has to change:

```text
error[E0003]: Non-exhaustive match on 'Opt': variant 'None' not covered; add
a 'case None:' arm or a 'default:' arm
```

`match` takes tagged enums only. Handing it a plain enum is an error:

```text
error[E0003]: match expression must be a tagged enum type, got 'Color'
```

The same shape reads a [`Result` or an `Option`](types.md):

```mettle
match (half(8)) {
  case Ok(v): { println("ok {v}"); }
  case Err(e): { println("err {e}"); }
}
```

When two enums in scope share a variant name, qualify the constructor:
`Shape.Rect(3, 4)`. A `case` label may be bare, or name its enum or a module
alias, as `case Shape.Rect(w, h):` or `case open.Square(w):`. A label that names
another enum than the one being matched is an error.

`try` is a `match` written for you: `try f()` gives the value inside an `Ok`
or a `Some`, and returns anything else from the function.
[Types](types.md#result-and-option) has the rules.

## return

`return expr` leaves the function with a value. A function declared with no
return type leaves with a bare `return`, or by running off the end.

## panic

`panic(message)` stops the program. It needs no import. The message is any
`string`, interpolation included, and the crash report prints it with the
function and the stack; a build with `-s` names the statement:

```mettle
fn half(x: int32) -> int32 {
  if (x % 2 != 0) { panic("odd value {x}"); }
  return x / 2;
}
```

```text
panic: odd value 7
  --> half.mettle:2:21 in half
```

The process exits with code 1. `panic` never returns, so it can stand where a
value is due: `if (x > 0) x else panic("needs a positive value")`. Under
`mettle test` a panic fails the test and prints the message.

## defer and errdefer

`defer` runs a statement when the enclosing scope ends, whichever way control
leaves it: falling off the end, `return`, `break`, `continue`, or a `return`
out of a `switch` case. Deferred statements run in reverse order of
declaration.

Inside a loop body, a `defer` runs at the end of each iteration:

```mettle
for i in 0..2 {
  defer println("end {i}");
  println("body {i}");
}
```

```text
body 0
end 0
body 1
end 1
```

A deferred call takes its arguments, the function value it calls through and
its method receiver when the `defer` runs. `defer items[i].close()` closes the
element `i` named at that point.

`errdefer` runs only on the error path. It pairs with `defer` for work that has
to be undone when a step fails. An `errdefer` inside a block runs only for an
error return from inside that block. [Declarations](declarations.md) shows both
together.

What counts as the error path depends on what the function returns:

| Return type | Error path |
|-------------|------------|
| `Result<T, E>` | returning `Err` |
| an integer or `bool` | returning nonzero, the status-code convention |
| a pointer | returning null |
| a float | never; `0.0` is an ordinary result |
| `void`, a struct, an array | never |

A pointer is the case worth reading twice, because the test is the other way
round from the integer one:

```mettle
fn make(ok: int32) -> Buf* {
  var p: Buf* = new Buf;
  errdefer release(p);
  if (ok == 0) { return (Buf*)0; }   // null: release(p) runs
  return p;                          // non-null: it does not
}
```

## comptime for

`comptime for` runs while compiling and leaves nothing behind at run time. The
loop is expanded once per element and the binding is a compile-time value.

Inside a function it generates statements:

```mettle
comptime for f in typeof(Point).fields {
  println("field {f.name} at {f.offset}");
}
```

At file scope it generates declarations, and each generated name must come
from the binding. [Declarations](declarations.md) covers `ident(...)` and the
rules that go with it.

There are five sequences. `typeof(T).fields` reflects on a type the program
declared, and `typeof(E).variants` on an enum: each variant answers to
`.name`, `.index`, `.value`, `.carries` and, when it carries something,
`.type`. `.length` counts either one, and a `const` that holds the count sizes
an array. An array literal of numbers, strings or types is a sequence written
in place, `comptime for n in [2, 3, 5]`. `TABLE.rows` reads a `const` holding
an array literal, which is how a program generates from data it wrote down:

```mettle
struct Op { name: string; code: int32; }

const OPS: Op[2] = [ { name: "add", code: 1 }, { name: "mul", code: 2 } ];

comptime for op in OPS.rows {
  println("{op.name} is {op.code}");
}
```

A row of a struct answers to its own columns, and to `.index`. A row of a plain
value is that value, so a `const int32[4]` binds an `int32` each time round.

The fifth is a range, `lo..hi` or `lo..=hi`, whose bounds the compiler knows:
literals, constants, and the columns of an enclosing binding. Each value gets
its own copy of the body, so a loop over a row's count is unrolled by
construction. The binding takes its type from the upper bound, as a run-time
range counter does:

```mettle
comptime for op in OPS.rows {
  fn ident("repeat_", op.name)(x: int32) -> int32 {
    var total: int32 = 0;
    comptime for i in 0..op.code {
      total = total + x * i;
    }
    return total;
  }
}
```

A bound the compiler cannot compute is refused, naming the bound.

A binding may stand where a type goes. `f.type` names a field's type, a
binding that holds a number sizes an array, and `ident(...)` names a type the
same iteration generated:

```mettle
comptime for f in typeof(Point).fields {
  fn ident("zero_", f.name)() -> f.type {
    var z: f.type = 0;
    return z;
  }
}

comptime for n in [2, 3, 5] {
  struct ident("Vec", textof(n)) { items: int32[n]; }
  fn ident("make_", textof(n))() -> ident("Vec", textof(n)) {
    var v: ident("Vec", textof(n));
    return v;
  }
}
```

A directive may generate a type, and a later directive may reflect on it.
Module-scope expansion retires one directive per round and registers the types
that round generated before the next one resolves its sequence, so a struct
written by the first directive is a type the second reads the fields of. The
ledger counts the rounds it took to settle:

```text
comptime expansion: 2 sites, 11 nodes generated, 2 rounds to settle
```

A directive that generates a directive that generates a directive settles the
same way, and a chain that does not settle after 4096 rounds is a build that
says so.

## Text built while compiling

`textof(x)` is the compile-time spelling of a constant, and `+` joins strings
the compiler already knows:

```mettle
const TAG_ID: string = "wire/" + textof(1);
```

Strings the compiler knows also compare with `==`, `!=`, `<`, `<=`, `>` and
`>=`, answer `.length`, index to a byte with `s[i]`, and fold through
`str_slice`, `str_trim`, `str_trim_start`, `str_trim_end`, `str_compare`,
`str_contains`, `str_starts_with`, `str_ends_with` and `str_count`, with the
same answers those functions give at run time:

```mettle
const NAME: string = "metal-mettle";
const PREFIX: string = str_slice(NAME, 0, 5);
const LONG: bool = NAME.length > 8;
```

A `const string` whose initializer folds becomes the literal it folds to, so
everything after that point sees one ordinary string literal, `mettle expand`
prints it as one, and both ends of a generated wire format read the same tag
because there is only one. The bytes are on the expansion ledger and under
`--expansion-budget`, so text built while compiling is a cost with a name.

## Constants computed by a function

A global's initializer may run any code this program defines
([Globals](declarations.md#globals) covers the order and the rules). The
compile-time interpreter runs it, and what it returns is what gets laid out in
the object file:

```mettle
fn squares() -> int32[8] {
  var t: int32[8];
  var i: int64 = 0;
  while (i < 8) { t[i] = (int32)(i * i); i = i + 1; }
  return t;
}

const SQUARES: int32[8] = squares();
```

There is no second evaluator with a smaller language in it: this is the same
interpreter that runs `@test`, holds the optimizer to `--verify` and runs the
rules, so any function it can run can compute a constant. It runs under a fuel
budget, so a table that does not finish computing is a build that stops rather
than one that hangs. A call to an `extern` has no body here to run, and is
refused with a source location as it always was.

A compile-time binding of a type's field cannot become a run-time value.
Assigning `f` itself to an `int64` is an error, because generated code gets the
trust hand-written code gets. A table's columns are ordinary constants, so they
go wherever a constant of their type goes.

## asm

An `asm` block holds x86-64 instructions. Mnemonics and register names inside
it are recognized without regard to case, and they mean nothing outside it.
The optimizer does not look inside a block, and a loop containing one does not
vectorize.

## See also

- [Expressions](expressions.md)
- [Declarations](declarations.md)
- [Types](types.md)
