# 12. Compile-time evaluation

```ebnf
comptime-for = "comptime" "for" name "in" expression [ ( "..=" | ".." ) expression ]
               "{" { statement | declaration } "}" ;
composed-name = "ident" "(" expression { "," expression } ")" ;
rewrite-declaration = "rewrite" name "(" parameters ")" "->" type
                      "{" { rewrite-clause } "}" [ proof ] ;
rewrite-clause = ( "from" | "to" | "where" ) expression end ;
theorem-declaration = "theorem" name "(" [ parameters ] ")" [ "where" expression ]
                      "{" expression [ end ] "}" [ proof ] ;
proof = "by" tactic [ ";" ] | "proof" "{" { tactic end } "}" ;
tactic = "smt" | "auto" | "simp" | "show" | "split"
       | "unfold" [ name { "," name } ]
       | "induction" name
       | ( "cases" | "assert" ) expression
       | ( "use" | "rewrite" ) name "(" [ arguments ] ")" ;
```

## 12.1 comptime for

`ct.for.expand` `comptime for x in S { body }` is replaced during
translation by one copy of `body` for each element of `S`, in order, with
`x` bound to that element. Inside a function the body holds statements, and
at module scope it holds declarations.

```mettle run
import "std/io";

fn main() -> int32 {
  comptime for i in 0..3 { print("{i} "); }
  println("");
  return 0;
}
```

```text
0 1 2 
```

`ct.for.sequence` `S` is a range with constant bounds, `typeof(T).fields`,
`typeof(E).variants` where `E` is an enum, or `C.rows` where `C` is a `const`
array literal.

```mettle run
import "std/io";

struct Op { name: string; code: int32; }

const OPS: Op[2] = [ { name: "add", code: 1 }, { name: "mul", code: 2 } ];

fn main() -> int32 {
  comptime for op in OPS.rows { print("{op.name}={op.code} "); }
  println("");
  return 0;
}
```

```text
add=1 mul=2 
```

```mettle reject E0003
fn main(argc: int32, argv: cstring*) -> int32 {
  var total: int32 = 0;
  comptime for i in 0..argc { total = total + i; }
  return total;
}
```

`ct.for.name` A declaration in a module-scope body is named by `ident(...)`,
whose arguments are compile-time strings joined in order. Two generated
declarations of one name are ill-formed.

```mettle run
import "std/io";

struct Pair { a: int32; b: int32; }

comptime for f in typeof(Pair).fields {
  const ident("OFFSET_", f.name): int64 = f.offset;

  fn ident("end_of_", f.name)(base: int64) -> int64 { return base + f.offset; }
}

fn main() -> int32 {
  println("{OFFSET_a} {OFFSET_b} {end_of_b(100)}");
  return 0;
}
```

```text
0 4 104
```

`ct.for.rounds` Module-scope directives expand in rounds. Types declared by
one round are visible to the sequences of the next, until no directive
remains (`conf.accept` gives the limit).

```mettle run
import "std/io";

const NAMES: string[2] = [ "left", "right" ];

comptime for n in NAMES.rows {
  struct ident("Box_", n) { value: int32; }
}

comptime for f in typeof(Box_left).fields {
  fn ident("read_", f.name)(b: Box_left) -> int32 { return b.value; }
}

fn main() -> int32 {
  var b: Box_left = { value: 6 };
  println("{read_value(b)}");
  return 0;
}
```

```text
6
```

## 12.2 Reflection

`ct.type.members` `typeof(T)` has type `Type`, with members `fields`, `size`,
`name`, `id` and `owns`. An element of `fields` has type `Field`, with members
`name`, `type`, `offset` and `index`. Where `T` is an enum, `variants` has one
element for each variant, with members `name`, `index`, `value`, `carries` and
`type`. `length` of `fields` or of `variants` is an integer constant.

```mettle run
import "std/io";

struct Mixed { a: int8; b: int64; }

fn main() -> int32 {
  println("{typeof(Mixed).size} {typeof(Mixed).owns}");
  comptime for f in typeof(Mixed).fields {
    println("{f.index} {f.name} {f.type.size} {f.offset}");
  }
  return 0;
}
```

```text
16 0
0 a 1 0
1 b 8 8
```

`ct.type.no-runtime` A value of type `Type` or `Field` does not exist at run
time. Storing one in a variable, passing it or returning it is ill-formed.

```mettle reject E0004
struct Pair { a: int32; b: int32; }

fn main() -> int32 {
  var total: int64 = 0;
  comptime for f in typeof(Pair).fields { total = f; }
  return (int32)total;
}
```

`ct.text.join` `textof(c)` is the text of the constant `c` as a compile-time
string, and `+` joins compile-time strings into one literal.

```mettle run
import "std/io";

const TAG: string = "wire/" + textof(7);

fn main() -> int32 {
  println(TAG);
  return 0;
}
```

```text
wire/7
```

## 12.3 Evaluated initializers

`ct.eval.call` The initializer of a module-scope `var`, and of an aggregate
`const`, may call a function of the program (`decl.var.global`,
`decl.const.aggregate`). The implementation executes the call during
translation with the run-time semantics of this standard. A call that reaches
an `extern` with no body, or that exceeds the implementation's step limit, is
ill-formed.

```mettle run
import "std/io";

fn triangle(n: int32) -> int32 {
  var t: int32 = 0;
  for i in 0..=n { t = t + i; }
  return t;
}

var T10: int32 = triangle(10);

fn main() -> int32 {
  println("{T10}");
  return 0;
}
```

```text
55
```

```mettle reject E0003
extern fn outside() -> int32;

var n: int32 = outside();

fn main() -> int32 {
  return n;
}
```

## 12.4 Tests

`ct.test.pass` A function marked `@test` takes no parameters and returns
`int32`. It passes when it returns 0 and neither faults nor leaks. `@test`
functions are not part of the translated program.

```mettle test
fn add(a: int32, b: int32) -> int32 { return a + b; }

@test fn adds() -> int32 {
  if (add(2, 2) != 4) { return 1; }
  return 0;
}
```

## 12.5 Rewrite rules

`ct.rewrite.sound` A `rewrite` declaration states that `from` and `to` are
equal for the arguments its `where` clause admits. A rule whose sides the
implementation finds unequal is ill-formed. A rule may be applied or not;
applying it does not change observable behaviour.

```mettle
rewrite twice_plus(a: int64) -> int64 {
  from a + a;
  to a * 2;
}

fn main() -> int32 {
  return 0;
}
```

```mettle reject none flags=-O
rewrite bad_div(x: int64) -> int64 {
  from x / 2;
  to x >> 1;
}

fn main() -> int32 {
  return 0;
}
```

## 12.6 Theorems and prove

`ct.theorem.claim` A `theorem` whose proof the implementation checks is
well-formed. One whose proof fails is ill-formed. A theorem generates no code.

```mettle
theorem low_bit(x: uint64) {
  (x & 1) == x % 2
} by smt;

fn main() -> int32 {
  return 0;
}
```

```mettle reject none
theorem wrong(x: int64) {
  x + 1 > x
} by smt;

fn main() -> int32 {
  return 0;
}
```

`ct.prove.site` `prove(c)` inside a function is well-formed when the
implementation proves that `c` is true each time control reaches it. It
generates no code. `invariant(c)`, as the first statement of a loop body,
states a condition that holds each time the loop test is reached, and is
proved in the same way.

```mettle run
import "std/io";

fn clamp_index(i: int64, n: int64) -> int64 {
  if (n <= 0) { return 0; }
  var j: int64 = i;
  if (j < 0) { j = 0; }
  if (j >= n) { j = n - 1; }
  prove(j >= 0 && j < n);
  return j;
}

fn main() -> int32 {
  println("{clamp_index(9, 4)}");
  return 0;
}
```

```text
3
```

```mettle reject none
fn halve(x: int64) -> int64 {
  prove(x / 2 * 2 == x);
  return x / 2;
}

fn main() -> int32 {
  return (int32)halve(0);
}
```

> Which claims an implementation can prove is not specified beyond
> `ref.type.minimum`. A program that relies on `theorem` or `prove` is
> portable only with a solver at least as strong as `mettle`'s
> ([proofs.md](../docs/proofs.md)).

## 12.7 Clauses on functions

`ct.reference.twin` `reference f` after a signature states that the function
computes what `f` computes. An implementation that finds an input on which
they differ rejects the program.

```mettle
fn abs_slow(x: int32) -> int32 {
  if (x < 0) { return -x; }
  return x;
}

fn abs_fast(x: int32) -> int32 reference abs_slow {
  var m: int32 = x >> 31;
  return (x ^ m) - m;
}

fn main() -> int32 {
  return abs_fast(-3) - 3;
}
```

```mettle reject T0001
fn abs_slow(x: int32) -> int32 {
  if (x < 0) { return -x; }
  return x;
}

fn abs_fast(x: int32) -> int32 reference abs_slow {
  return x;
}

fn main() -> int32 {
  return abs_fast(0);
}
```

> `explain RNNNN "text"` gives a `@rule` function a diagnostic code
> ([rules.md](../docs/rules.md)). Rules are outside the standard.
