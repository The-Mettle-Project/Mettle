# 7. Statements

```ebnf
block = "{" { statement } "}" ;
statement = variable-declaration | device-variable
          | if-statement | while-statement | for-statement
          | switch-statement | match-statement
          | decorated-statement | labeled-statement
          | return-statement | break-statement | continue-statement
          | defer-statement | fallthrough-statement
          | comptime-for | asm-block
          | barrier-statement | dispatch-statement
          | block
          | assignment
          | expression end
          | ";" ;
end = ";" | end-of-line | ! ! "}" | end-of-module ;
assignment = place assignment-operator expression end
           | place ( "++" | "--" ) end
           | ( "++" | "--" ) place end ;
assignment-operator = "=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|="
                    | "^=" | "<<=" | ">>=" ;
place = unary-expression ;
decorated-statement = decorator { decorator } statement ;
```

The last statement of a block may omit its `end` before `}`. Chapter 5
defines `variable-declaration`, chapter 12 `comptime-for`, chapter 13
`asm-block`.

## 7.1 Scope

`stmt.scope.block` A block opens a scope. A name declared in a block is
visible from the end of its declaration to the end of the block, and it
shadows a declaration of the same name in an enclosing block or at module
scope.

```mettle run
import "std/io";

var level: int32 = 1;

fn main() -> int32 {
  var level: int32 = 2;
  {
    var level: int32 = 3;
    print("{level} ");
  }
  println("{level}");
  return 0;
}
```

```text
3 2
```

`stmt.scope.parameter` A local declared in the outermost block of a function
with the name of one of its parameters is ill-formed. A nested block may
shadow a parameter.

```mettle reject E0003
fn twice(n: int32) -> int32 {
  var n: int32 = 2;
  return n * 2;
}

fn main() -> int32 {
  return twice(1);
}
```

`stmt.scope.redeclare` Declaring a name twice in one block is ill-formed.

```mettle reject E0003
fn main() -> int32 {
  var n: int32 = 1;
  var n: int32 = 2;
  return n;
}
```

## 7.2 Expression statements and assignment

`stmt.expr.kinds` An expression used as a statement is a call. Any other
expression in statement position is ill-formed, because its value would be
discarded.

```mettle reject E0003
fn main() -> int32 {
  var n: int32 = 1;
  n + 1;
  return n;
}
```

`stmt.assign.simple` `p = e` converts `e` implicitly to the type of the
place `p` (section 4.15) and stores it. Assignment is a statement and has no
value.

```mettle reject E0002
fn main() -> int32 {
  var a: int32 = 0;
  var b: int32 = 0;
  a = b = 1;
  return a;
}
```

`stmt.assign.order` The right side is evaluated before the place on the left
is written.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[2] = [1, 2];
  var i: int32 = 0;
  xs[i] = xs[i + 1] + xs[i];
  println("{xs[0]} {xs[1]}");
  return 0;
}
```

```text
3 2
```

`stmt.assign.compound` `p op= e` is `p = p op e` with `p` evaluated once.

```mettle run
import "std/io";

fn next(counter: int32*) -> int32 {
  *counter = *counter + 1;
  return *counter - 1;
}

fn main() -> int32 {
  var xs: int32[3] = [10, 20, 30];
  var at: int32 = 0;
  xs[next(&at)] += 5;
  xs[2] <<= 1;
  println("{xs[0]} {xs[1]} {xs[2]} {at}");
  return 0;
}
```

```text
15 20 60 1
```

The place is evaluated before `e`, so `e` cannot redirect the write:

```mettle run
import "std/io";

fn bump(at: int32*) -> int32 {
  *at = *at + 1;
  return 100;
}

fn main() -> int32 {
  var xs: int32[2] = [1, 2];
  var i: int32 = 0;
  xs[i] += bump(&i);
  println("{xs[0]} {xs[1]} {i}");
  return 0;
}
```

```text
101 2 1
```

> The consequence for a growing buffer: in `list->data[i] += push(list)`, if
> `push` reallocates `data`, the store goes to the old block. Write
> `var v = push(list);` first.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 6;
  n += 4;
  n -= 1;
  n *= 2;
  n /= 3;
  n %= 4;
  n |= 8;
  n &= 12;
  n ^= 5;
  n <<= 2;
  n >>= 1;
  println("{n}");
  return 0;
}
```

```text
26
```

`stmt.assign.increment` `p++` and `p--` are statements equal to `p += 1` and
`p -= 1`. There is no prefix form with a value and no use inside an
expression.

```mettle run
import "std/io";

fn main() -> int32 {
  var i: int32 = 5;
  i++;
  i++;
  i--;
  println("{i}");
  return 0;
}
```

```text
6
```

```mettle reject E0002
fn main() -> int32 {
  var i: int32 = 5;
  var j: int32 = i++;
  return j;
}
```

`stmt.assign.const` Assigning to a `const`, or to any element or field
reached from it through arrays and struct values, is ill-formed. A write
through a pointer that a `const` holds writes the pointed-to object and is not
affected.

```mettle reject E0003
fn main() -> int32 {
  const limit: int32 = 4;
  limit = 5;
  return limit;
}
```

```mettle reject E0003
const TABLE: int32[3] = [1, 2, 3];

fn main() -> int32 {
  TABLE[1] = 50;
  return TABLE[1];
}
```

`stmt.assign.tuple` `(a, b) = f()` stores the results of a function with a
parenthesized result list (`decl.fn.results`) into the listed places, left to
right. The count of places equals the count of results.

```mettle run
import "std/io";

fn divmod(a: int32, b: int32) -> (int32, int32) {
  return (a / b, a % b);
}

fn main() -> int32 {
  var q: int32 = 0;
  var r: int32 = 0;
  (q, r) = divmod(17, 5);
  println("{q} {r}");
  return 0;
}
```

```text
3 2
```

## 7.3 if

```ebnf
if-statement = "if" conditional [ "else" body ] ;
conditional = "(" expression ")" body | expression block ;
body = block | statement ;
condition = expression ;
```

`stmt.if.condition` The condition converts implicitly to `bool`
(`type.convert.bool`), so an integer condition is true when nonzero. The
parentheses around a condition are optional when a block follows.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 3;
  if n > 2 { print("big "); }
  if (n) { print("nonzero "); }
  if (n == 0) { print("zero"); } else if (n < 0) { print("neg"); } else { println("pos"); }
  return 0;
}
```

```text
big nonzero pos
```

> A pointer is not accepted as a condition. Write `p != 0`.

```mettle reject E0004
fn main() -> int32 {
  var n: int32 = 1;
  var p: int32* = &n;
  if (p) { return 1; }
  return 0;
}
```

## 7.4 Loops

```ebnf
while-statement = "while" conditional [ "else" body ] ;
for-statement = "for" name [ ":" type ] "in" expression [ ( "..=" | ".." ) expression ] body [ "else" body ]
              | "for" "(" [ for-init ] ";" [ expression ] ";" [ for-step ] ")" body [ "else" body ] ;
for-init = ( "var" | "const" ) name [ ":" type ] [ "=" expression ] | place "=" expression ;
for-step = place ( assignment-operator expression | "++" | "--" )
         | ( "++" | "--" ) place
         | expression ;
labeled-statement = name ":" ( while-statement | for-statement | block | decorated-statement ) ;
break-statement = "break" [ ! end-of-line name ! "(" ! "." ! "[" ] [ ! end-of-line expression ] end ;
continue-statement = "continue" [ ! end-of-line name ] end ;
```

`stmt.while.loop` `while c { body }` evaluates `c` before each iteration and
runs the body while it is true.

```mettle run
import "std/io";

fn main() -> int32 {
  var i: int32 = 0;
  while i < 3 {
    print("{i} ");
    i += 1;
  }
  println("");
  return 0;
}
```

```text
0 1 2 
```

`stmt.for.range` `for i in lo..hi` runs the body with `i` equal to `lo`,
`lo + 1`, and so on up to `hi - 1`. `lo..=hi` includes `hi`. The body does
not run when `lo >= hi`. Unless the statement writes one, the counter's type
is chosen from the types of `lo` and `hi`. Where `lo` is an integer literal, it
is the type of `hi` if that type is at least 4 bytes wide and can hold `lo`,
and the literal's type otherwise. Where `hi` is an integer literal, it is the
type of `lo`. Where neither is, it is the type of `hi` if `lo` converts to it
implicitly, and the type of `lo` otherwise.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int64 = 3;
  for i in 0..n { print("{i} "); }
  for i in 1..=3 { print("{i} "); }
  for i in 5..2 { print("never"); }
  for i: uint8 in 254..255 { print("{i}"); }
  println("");
  return 0;
}
```

```text
0 1 2 1 2 3 254
```

```mettle run
import "std/io";

fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var n: int64 = 1;
  for i in 0..n { println("{size_of(i)}"); }
  return 0;
}
```

```text
8
```

`stmt.for.range-once` Both bounds of a range are evaluated once, before the
first iteration.

```mettle run
import "std/io";

fn bound(n: int32) -> int32 {
  print("b{n} ");
  return n;
}

fn main() -> int32 {
  for i in bound(0)..bound(2) { print("{i} "); }
  println("");
  return 0;
}
```

```text
b0 b2 0 1 
```

A body that writes a variable the bound reads does not change the number of
iterations:

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 3;
  for i in 0..n {
    n = n - 1;
    print("{i} ");
  }
  println("{n}");
  return 0;
}
```

```text
0 1 2 0
```

> `mettle` copies a bound into a local named `__rangeN` when the body can
> change it (`for_hold_bounds`, `src/semantic/type_checker_stmt.c`), and
> `mettle expand` prints the copy. Other bounds stay in the condition, where
> the prover and the vectorizers read them.

`stmt.for.each` `for x in s`, with `s` an array, a slice or a view, runs the
body once per element in index order with `x` holding a copy of the element.
Over a `string` it binds each byte as a `char`. `s` is evaluated once.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[3] = [1, 2, 3];
  for x in xs {
    x = x * 10;
    print("{x} ");
  }
  for c in "ab" { print("{c}"); }
  println(" {xs[0]}");
  return 0;
}
```

```text
10 20 30 ab 1
```

```mettle run
import "std/io";

fn main() -> int32 {
  var s: string = "abc";
  for c in s {
    s = "x";
    print("{c}");
  }
  println("");
  return 0;
}
```

```text
abc
```

`stmt.for.c` `for (init; cond; step) body` runs `init` once, then repeats:
test `cond`, run the body, run `step`. A declaration in `init` is scoped to
the loop.

```mettle run
import "std/io";

fn main() -> int32 {
  var sum: int32 = 0;
  for (var i: int32 = 0; i < 10; i += 1) { sum += i; }
  println("{sum}");
  return 0;
}
```

```text
45
```

> The range form has no step, so a loop that counts by 2 or counts down uses
> this form or `while`. `tests/test_compound_assign_for.mettle` covers it;
> [control-flow.md](../docs/control-flow.md) does not mention it.

`stmt.loop.break` `break` leaves the innermost enclosing loop or `switch`,
and `continue` starts the next iteration of the innermost enclosing loop.
Outside a loop both are ill-formed.

```mettle run
import "std/io";

fn main() -> int32 {
  for i in 0..10 {
    if (i == 1) { continue; }
    if (i == 4) { break; }
    print("{i} ");
  }
  println("");
  return 0;
}
```

```text
0 2 3 
```

```mettle reject E0003
fn main() -> int32 {
  break;
  return 0;
}
```

`stmt.loop.label` A loop or a block may carry a label, `name:`. `break name`
and `continue name` act on the labeled statement. A name after `break` is a
label when a statement with that label encloses the `break`; otherwise it is
a value (`stmt.value.loop`).

```mettle run
import "std/io";

fn main() -> int32 {
  outer: for i in 0..3 {
    for j in 0..3 {
      if (j == 2) { continue outer; }
      if (i == 2) { break outer; }
      print("{i}{j} ");
    }
  }
  println("");
  return 0;
}
```

```text
00 01 10 11 
```

```mettle reject E0003
fn main() -> int32 {
  for i in 0..3 {
    break missing;
  }
  return 0;
}
```

`stmt.loop.else` The `else` block of a loop runs when the loop ends because
its condition became false or its range was exhausted. It does not run after
`break`.

```mettle run
import "std/io";

fn find(xs: int32[], want: int32) {
  for x in xs {
    if (x == want) { println("found"); break; }
  } else {
    println("missing");
  }
}

fn main() -> int32 {
  var xs: int32[3] = [1, 2, 3];
  find(xs, 2);
  find(xs, 9);
  return 0;
}
```

```text
found
missing
```

## 7.5 switch

```ebnf
switch-statement = "switch" condition "{" { switch-case } "}" ;
switch-case = ( "case" case-label { "," case-label } | "default" ) ":" { statement } ;
case-label = case-bound [ ".." case-bound ] ;
case-bound = ( number | char-literal | type-name ) ! ! ( ":" | "," | ".." ) | expression ;
fallthrough-statement = "fallthrough" end ;
```

`stmt.switch.select` `switch` evaluates its integer operand once and runs the
first case with a label equal to it, or the `default` case when none is. With
no match and no `default`, nothing runs. Control leaves the `switch` at the
end of the selected case.

```mettle run
import "std/io";

fn name(code: int32) {
  switch (code) {
    case 1: { println("one"); }
    case 2: { println("two"); }
    default: { println("other"); }
  }
}

fn main() -> int32 {
  name(1);
  name(7);
  switch (5) { case 1: { println("unreached"); } }
  return 0;
}
```

```text
one
other
```

> C falls through by default. Mettle does not, and `break` in a case is
> redundant.

`stmt.switch.label` A case label is an integer constant expression or a
range `lo..hi` of two such constants. In a case label the range includes
`hi`, unlike `stmt.for.range`. Labels separated by commas share one body. Two
labels of one switch that cover a common value make the switch ill-formed.

```mettle reject E0003
fn pick(n: int32) -> int32 {
  switch (n) {
    case 4..6: { return 1; }
    case 5: { return 2; }
    default: { return 0; }
  }
}

fn main() -> int32 { return pick(5); }
```

```mettle run
import "std/io";

fn size(n: int32) {
  switch (n) {
    case 1, 2, 10..12: { println("small"); }
    default: { println("other"); }
  }
}

fn main() -> int32 {
  size(2);
  size(12);
  size(13);
  return 0;
}
```

```text
small
small
other
```

```mettle reject E0003
fn main(argc: int32, argv: cstring*) -> int32 {
  switch (argc) {
    case argc: { return 1; }
    default: { return 0; }
  }
}
```

`stmt.switch.unique` Two labels of one `switch` that cover a common value,
and two `default` cases, are ill-formed.

```mettle reject E0003
fn main(argc: int32, argv: cstring*) -> int32 {
  switch (argc) {
    case 1: { return 1; }
    case 1: { return 2; }
    default: { return 0; }
  }
}
```

`stmt.switch.fallthrough` A case with no body continues into the next case.
`fallthrough;` anywhere in a case body transfers control to the start of the
next case in source order. In the last case it is ill-formed.

```mettle run
import "std/io";

fn walk(code: int32) {
  switch (code) {
    case 1:
    case 2: { print("low "); fallthrough; }
    case 3: { print("three "); }
    default: { print("other "); }
  }
}

fn main() -> int32 {
  walk(1);
  walk(3);
  walk(9);
  println("");
  return 0;
}
```

```text
low three three other 
```

```mettle reject E0003
fn main(argc: int32, argv: cstring*) -> int32 {
  switch (argc) {
    case 1: { return 1; }
    default: { fallthrough; }
  }
  return 0;
}
```

`stmt.switch.enum` The operand of `switch` is an integer or a plain enum. A
`switch` on a plain enum lists every variant or has a `default`. One that
lists every variant and has no `default` leaves only through its arms, so a
function whose arms all return needs no `return` after it. A value that is
none of the variants, which only a cast (`expr.cast.enum`) can make, stops the
program with an error where the build keeps its run-time checks.

```mettle run
import "std/io";

enum Color { Red = 1, Green = 2 }

fn name(c: Color) -> string {
  switch (c) {
    case Color.Red: return "red";
    case Color.Green: return "green";
  }
}

fn main() -> int32 {
  var c: Color = Color.Green;
  switch ((int32)c) {
    case 1: { println("red"); }
    case 2: { println("green"); }
  }
  println(name(Color.Red));
  return 0;
}
```

```text
green
red
```

## 7.6 match

```ebnf
match-statement = "match" condition "{" { match-case } "}" ;
match-case = ( "case" name { "." name } [ "(" name { "," name } ")" ] | "default" ) ":" { statement } ;
```

`stmt.match.select` `match` evaluates its operand, a tagged enum, once and
runs the case that names the operand's variant. A case written
`Variant(name)` binds `name` to a copy of the payload for the duration of the
case body. A variant that carries several values binds one name per value, in
order, and a name written `_` binds nothing.

```mettle run
import "std/io";

enum Shape { Circle(float64), Square(int32), Empty }

fn area(s: Shape) -> float64 {
  match (s) {
    case Circle(r): { return 3.0 * r * r; }
    case Square(w): { return (float64)(w * w); }
    case Empty: { return 0.0; }
  }
}

fn main() -> int32 {
  println("{area(Circle(1.0))} {area(Square(3))} {area(Empty)}");
  return 0;
}
```

```text
3.0 9.0 0.0
```

`stmt.match.qualified` A case may name its variant through the enum, as
`case E.V(x):`, or through a namespace (`mod.import.path`). A case that names
an enum other than the operand's type is ill-formed.

```mettle run
import "std/io";

enum Shape { Circle(float64), Square(int32), Empty }

fn main() -> int32 {
  match (Shape.Square(3)) {
    case Shape.Square(w): { println("{w}"); }
    default: { println("other"); }
  }
  return 0;
}
```

```text
3
```

```mettle reject E0003
enum Shape { Circle(float64), Empty }
enum Tile { Circle(float64), Blank }

fn main() -> int32 {
  match (Shape.Empty) {
    case Tile.Circle(r): { return 1; }
    default: { return 0; }
  }
}
```

`stmt.match.exhaustive` A `match` has a case for every variant of the enum,
or a `default` case. Otherwise the program is ill-formed.

```mettle reject E0003
enum Shape { Circle(float64), Square(int32), Empty }

fn main() -> int32 {
  var s: Shape = Empty;
  match (s) {
    case Circle(r): { return (int32)r; }
    case Square(w): { return w; }
  }
  return 0;
}
```

`stmt.match.operand` The operand of `match` is a tagged enum. A plain enum
or an integer is ill-formed there.

```mettle reject E0003
enum Color { Red = 1, Green = 2 }

fn main() -> int32 {
  var c: Color = Color.Red;
  match (c) {
    default: { return 1; }
  }
  return 0;
}
```

`stmt.match.values` A case binds as many names as its variant carries values.
Any other count is ill-formed.

```mettle reject E0003
enum Shape { Rect(int32, int32), Empty }

fn main() -> int32 {
  var s: Shape = Rect(3, 4);
  match (s) {
    case Rect(w): { return w; }
    case Empty: { return 0; }
  }
  return 0;
}
```

```mettle run
import "std/io";

enum Shape { Rect(int32, int32), Labeled(string, int32), Empty }

fn main() -> int32 {
  var shapes: Shape[3] = [Rect(3, 4), Labeled("unit", 1), Empty];
  for i in 0..3 {
    match (shapes[i]) {
      case Rect(w, h): { print("{w * h} "); }
      case Labeled(_, n): { print("{n} "); }
      case Empty: { print("none"); }
    }
  }
  println("");
  return 0;
}
```

```text
12 1 none
```

> There are no nested patterns, guards or literal patterns. A case names one
> variant and binds its values by position.

## 7.7 return

```ebnf
return-statement = "return" [ ! end-of-line expression ] end ;
```

`stmt.return.value` `return e` converts `e` implicitly to the function's
result type and returns it. In a function with no result type, `return` takes
no operand.

```mettle reject E0004
fn name() -> int32 {
  return "seven";
}

fn main() -> int32 {
  return name();
}
```

`stmt.return.missing` A function with a result type whose body can reach its
closing brace without a `return` or a tail expression (`stmt.value.function`)
is ill-formed.

```mettle reject E0003
fn sign(n: int32) -> int32 {
  if (n < 0) { return -1; }
}

fn main() -> int32 {
  return sign(1);
}
```

`stmt.return.panic` `panic(message)` is a built-in function that writes
`message` and faults. It never returns, and it needs no import.

```mettle fault
fn half(x: int32) -> int32 {
  if (x % 2 != 0) { panic("odd value {x}"); }
  return x / 2;
}

fn main(argc: int32, argv: cstring*) -> int32 {
  return half(argc + 6);
}
```

```text
panic: odd value 7
```

## 7.8 defer and errdefer

```ebnf
defer-statement = ( "defer" | "errdefer" ) statement ;
```

`stmt.defer.scope` `defer s` registers `s` to run when control leaves the
enclosing block by any path: reaching its end, `return`, `break` or
`continue`. Deferred statements of one block run in reverse order of
registration. A `defer` that control never reached does not run.

```mettle run
import "std/io";

fn work(early: bool) {
  defer println("first registered");
  if (early) { return; }
  defer println("second registered");
  println("body");
}

fn main() -> int32 {
  work(false);
  work(true);
  for i in 0..2 {
    defer println("end of iteration {i}");
    if (i == 0) { continue; }
    println("iteration 1 body");
  }
  return 0;
}
```

```text
body
second registered
first registered
first registered
end of iteration 0
iteration 1 body
end of iteration 1
```

`stmt.defer.return-value` The operand of `return` is evaluated before the
deferred statements run, so a deferred statement cannot change the value
returned.

```mettle run
import "std/io";

var total: int32 = 1;

fn read() -> int32 {
  defer total = 100;
  return total;
}

fn main() -> int32 {
  var seen: int32 = read();
  println("{seen} {total}");
  return 0;
}
```

```text
1 100
```

> `tests/test_defer_global_assignment.mettle` asserts this. It sat failing
> and unregistered until `tests/run_fixture_manifest.py` was added.

`stmt.defer.arguments` A deferred call evaluates its operands when the
`defer` statement executes, and performs the call at scope exit. The
operands are the arguments, the function value of a call through a variable,
and the receiver of a method call. A receiver that names a place, such as
`a[i]` or `p.field`, is fixed to that place when the `defer` executes, with
any index or pointer in it read then; the method reads and writes the place
at scope exit. `defer drop(x)` is the exception (`own.drop.defer`).

```mettle run
import "std/io";

struct Tally {
  n: int32;
  method show(tag: int32) { println("tally {tag} holds {this.n}"); }
}

fn first(n: int32) { println("first saw {n}"); }
fn second(n: int32) { println("second saw {n}"); }

fn main() -> int32 {
  var n: int32 = 1;
  var tallies: Tally[2];
  tallies[0].n = 10;
  tallies[1].n = 20;
  var i: int32 = 0;
  var call: fn(int32) -> void = &first;
  defer println("deferred saw {n}");
  defer tallies[i].show(n);
  defer call(n);
  n = 2;
  i = 1;
  call = &second;
  tallies[0].n = 11;
  println("body saw {n}");
  return 0;
}
```

```text
body saw 2
first saw 1
tally 1 holds 11
deferred saw 1
```

`stmt.defer.jumps` A deferred statement runs while its scope is already
ending, so control cannot leave it for anywhere else. A `return`, a
`break` or `continue` whose loop encloses the `defer`, a `fallthrough`
whose switch encloses it, or a `yield` whose value block encloses it, inside a
`defer` or `errdefer` body, is ill-formed. A jump to a loop, switch or value
block written inside the body is well-formed, and so is a `return` inside a
lambda written inside the body.

```mettle reject E0003
fn main() -> int32 {
  for i in 0..3 {
    defer { break; }
  }
  return 0;
}
```

`stmt.defer.fault` Deferred statements do not run when execution ends in a
fault, in `panic`, or in a call to a function that does not return.

```mettle fault absent=cleanup
import "std/io";

fn main(argc: int32, argv: cstring*) -> int32 {
  defer println("cleanup");
  if (argc > 0) { panic("stopped"); }
  return 0;
}
```

```text
panic: stopped
```

`stmt.errdefer.path` `errdefer s` is `defer s` restricted to the error path
of the function. The error path is a `return` whose value is: the `Err`
variant, for a function returning `Result`; nonzero, for an integer or `bool`
result; the null pointer, for a pointer result. A function with a float,
struct, array or no result has no error path. An `errdefer` belongs to the
block that registers it: it runs for an error `return` that leaves that
block, and is dropped when the block ends any other way.

```mettle run
import "std/io";
import "std/core";

fn step(n: int32) -> Result<int32, string> {
  errdefer println("rolling back");
  defer println("always");
  if (n < 0) { return Err("negative"); }
  return Ok(n);
}

fn status(code: int32) -> int32 {
  errdefer println("status {code} is an error");
  return code;
}

fn main() -> int32 {
  match (step(1)) { default: { } }
  match (step(-1)) { default: { } }
  var a: int32 = status(0);
  var b: int32 = status(3);
  println("{a} {b}");
  return 0;
}
```

```text
always
always
rolling back
status 3 is an error
0 3
```

> The integer and pointer cases point opposite ways: 0 is success for an
> integer and failure for a pointer. That follows C status codes and
> `malloc`, and it means an `errdefer` in a function that returns a count
> fires on every nonzero count.

## 7.9 Control flow as a value

```ebnf
value-block = [ name ":" ] block ;
if-expression = "if" ( "(" expression ")" arm | expression block ) "else" arm ;
arm = block | jump | expression ;
jump = ( "return" | "break" | "continue" ) [ ! "," ! "}" ! end-of-line expression ] ;
switch-expression = "switch" condition "{" { switch-arm } "}" ;
switch-arm = ( "case" case-label { "," case-label } | "default" ) ":" arm [ "," | ";" ] ;
match-expression = "match" condition "{" { match-arm } "}" ;
match-arm = ( "case" name [ "(" name { "," name } ")" ] | "default" ) ":" arm [ "," | ";" ] ;
loop-expression = [ name ":" ] ( while-statement | for-statement ) ;
```

`stmt.value.block` A block whose last item is an expression with no `end`
has that expression's value.

```mettle run
import "std/io";

fn main() -> int32 {
  var squared: int32 = {
    var t: int32 = 7;
    t * t
  };
  println("{squared}");
  return 0;
}
```

```text
49
```

`stmt.value.if` `if` used as a value has an `else`, and the value is that of
the arm taken. `switch` as a value has a `default`, and `match` as a value is
exhaustive as always. An arm of one expression needs no braces when the
condition is parenthesized.

```mettle run
import "std/io";

enum Shape { Circle(float64), Square(int32), Empty }

fn main() -> int32 {
  var n: int32 = 20;
  var size: int32 = if n < 16 { 16 } else { n * 2 };
  var bigger: int32 = if (n > size) n else size;
  var word: string = switch (n) {
    case 1: "one",
    case 2..9: "few",
    default: "many",
  };
  var s: Shape = Square(3);
  var side: int32 = match (s) {
    case Square(w): w,
    default: 0,
  };
  println("{size} {bigger} {word} {side}");
  return 0;
}
```

```text
40 40 many 3
```

```mettle reject E0002
fn main() -> int32 {
  var n: int32 = 20;
  var size: int32 = if (n < 16) { 16 };
  return size;
}
```

`stmt.value.type` Where the context gives a type, each arm converts
implicitly to it. Otherwise the arms have one common type, with an integer
literal arm taking the type of a non-literal arm; arms of two different
types are ill-formed.

```mettle reject E0003
fn main() -> int32 {
  var narrow: int32 = 1;
  var wide: int64 = 2;
  var pick = if (narrow > 0) { narrow } else { wide };
  return (int32)pick;
}
```

`stmt.value.diverge` An arm that ends in `return`, `break`, `continue` or a
call to a `@noreturn` function yields no value and places no constraint on
the type.

```mettle run
import "std/io";

fn first_even(xs: int32[]) -> int32 {
  for x in xs {
    var even: int32 = if (x % 2 == 0) { x } else { continue };
    return even;
  }
  return -1;
}

fn main() -> int32 {
  var xs: int32[3] = [3, 8, 5];
  println("{first_even(xs)}");
  return 0;
}
```

```text
8
```

`stmt.value.loop` `break e` gives the enclosing loop the value `e`. A loop
used as a value has an `else` arm that supplies the value when no `break`
runs, unless its condition is the literal `true`. `break name e` gives the
value to the labeled loop or block.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[3] = [4, 5, 6];
  var at: int32 = for i in 0..3 {
    if (xs[i] == 5) { break i; }
  } else {
    -1
  };
  var checked: int32 = guard: {
    if (at < 0) { break guard 0; }
    at * 100
  };
  println("{at} {checked}");
  return 0;
}
```

```text
1 100
```

`stmt.value.function` A function body whose last item is an expression with
no `end` returns that expression's value. `fn f() -> T = e;` is the same
function with `e` as its whole body.

```mettle run
import "std/io";

fn abs(x: int32) -> int32 {
  if (x < 0) { -x } else { x }
}

fn square(x: int32) -> int32 = x * x;

fn main() -> int32 {
  println("{abs(-3)} {square(4)}");
  return 0;
}
```

```text
3 16
```

> `main` is the exception: a trailing call in `main` is a statement and the
> exit status stays 0, with a warning when the call's value could have been
> the status ([control-flow.md](../docs/control-flow.md), "Functions").
