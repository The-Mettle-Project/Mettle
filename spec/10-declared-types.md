# 10. Declared types and deadlines

```ebnf
type-declaration = "type" name [ "<" name { "," name } ">" ] "=" type
                   [ "where" [ name ":" ] expression ] ";" ;
deadline = "where" "cycles" ( "<" | "<=" ) number ;
```

## 10.1 Aliases

`ref.type.alias` A `type` declaration whose type is a generic instance, with
no predicate, names that instance. The new name and the instance are one
type. With parameters, the alias substitutes its arguments into the instance.

```mettle run
import "std/io";

struct Handle<T> { index: uint32; }
struct Buffer { size: int64; }

type BufferHandle = Handle<Buffer>;
type Ring<T> = Handle<T>[4];

fn index_of(h: BufferHandle) -> uint32 { return h.index; }

fn main() -> int32 {
  var a: Handle<Buffer> = { index: 5 };
  var b: BufferHandle = a;
  var r: Ring<Buffer>;
  println("{index_of(b)} {index_of(a)} {r.length}");
  return 0;
}
```

```text
5 5 4
```

## 10.2 Predicates

`ref.type.predicate` `type N = B where p;` declares a type whose values are
the values of `B` for which `p` is true. Inside `p` the value is named
`value`, or the name written before a `:`.

```mettle run
import "std/io";

type Percent = int32 where value >= 0 && value <= 100;
type Slot = uint32 where n: n < 64;

fn show(p: Percent, s: Slot) { println("{p} {s}"); }

fn main() -> int32 {
  show(40, 3);
  return 0;
}
```

```text
40 3
```

`ref.type.read` A value of a declared type converts implicitly to its base
type, and operators treat it as the base type.

```mettle run
import "std/io";

type Percent = int32 where value >= 0 && value <= 100;

fn main() -> int32 {
  var p: Percent = 40;
  var n: int32 = p + 100;
  println("{n}");
  return 0;
}
```

```text
140
```

`ref.type.prove` A value of the base type converts to the declared type,
implicitly or by a cast, only where the implementation proves the predicate.
A conversion it cannot prove is ill-formed. There is no unchecked form.

```mettle run
import "std/io";

type Percent = int32 where value >= 0 && value <= 100;

fn grade(n: int32) -> int32 {
  if (n >= 0 && n <= 100) {
    var p: Percent = n;
    return p;
  }
  return -1;
}

fn main() -> int32 {
  println("{grade(55)} {grade(500)}");
  return 0;
}
```

```text
55 -1
```

```mettle reject P0001
type Percent = int32 where value >= 0 && value <= 100;

fn grade(n: int32) -> int32 {
  var p: Percent = n;
  return p;
}

fn main() -> int32 {
  return grade(5);
}
```

`ref.type.zero` A declared type whose predicate bounds its values to a range
that leaves out zero gets no value by default. A struct or array that holds
one, declared without an initializer or allocated by `new`, is ill-formed, and
so is a struct literal that leaves such a field out.

```mettle reject E0003
type Count = int32 where value >= 1 && value <= 100;

struct Bin { count: Count; }

fn main() -> int32 {
  var b: Bin;
  return (int32)b.count;
}
```

`ref.type.minimum` What a conforming implementation must be able to prove is
the following; proving more is permitted (`conf.extensions`). The predicate
is a conjunction of comparisons of the value with integer constants, and the
value is: a constant; a variable whose type's range satisfies the predicate;
a variable under a dominating `if` or after an early exit whose condition
implies the predicate, with no write to the variable in between; or `+`, `-`,
`*`, `/`, `%` by a constant, `&` with a constant, or `>>` by a constant over
operands with known ranges that cannot wrap.

```mettle run
import "std/io";

type Digit = int32 where value >= 0 && value < 10;
type Sample = int32 where value >= -32768 && value <= 32767;
type Gain = int32 where value >= 0 && value <= 32768;

fn early(n: int32) -> int32 {
  if (n < 0 || n > 9) { return -1; }
  var d: Digit = n;
  return d;
}

fn scale(s: Sample, g: Gain) -> Sample { return (Sample)((s * g) >> 15); }

fn low(b: uint8) -> Digit { return (Digit)((int32)b % 10); }

fn main() -> int32 {
  println("{early(4)} {scale(1000, 16384)} {low(237)}");
  return 0;
}
```

```text
4 500 7
```

> [types.md](../docs/types.md), "What the compiler proves from", lists what
> `mettle` proves beyond this: facts exported by callees, switch and match
> arms, loop counters, and relations to other bindings.

`ref.type.write` A write to a variable ends the facts established about it
before the write. A call or a store that may write memory ends the facts
about globals, about locals whose address was taken, and about anything read
through a pointer.

```mettle reject P0001
type Percent = int32 where value >= 0 && value <= 100;

fn grade(n: int32) -> int32 {
  if (n >= 0 && n <= 100) {
    n = n + 500;
    var p: Percent = n;
    return p;
  }
  return -1;
}

fn main() -> int32 {
  return grade(5);
}
```

## 10.3 Units

`ref.unit.distinct` A declared type with no predicate is a unit. A plain
value converts to it only by a cast, except a literal. `+` and `-` of two
different units are ill-formed, as is an implicit conversion between them.

```mettle run
import "std/io";

type Meters = float64;

fn main() -> int32 {
  var a: Meters = 2.0;
  var plain: float64 = 3.0;
  var b: Meters = (Meters)plain;
  println("{a + b} {a * 2.0}");
  return 0;
}
```

```text
5.0 4.0
```

```mettle reject E0003
type Meters = float64;
type Seconds = float64;

fn main() -> int32 {
  var m: Meters = 2.0;
  var s: Seconds = 3.0;
  return (int32)(m + s);
}
```

## 10.4 Struct predicates

`ref.struct.write` A declared type over a struct has a predicate over its
fields. A write to a field of such a value is ill-formed unless the
implementation proves the predicate holds after the write.

```mettle run
import "std/io";

struct Span { lo: int32; hi: int32; }

type Ordered = Span where value.lo <= value.hi;

fn width(s: Span) -> int32 {
  if (s.lo <= s.hi) {
    var o: Ordered = (Ordered)s;
    return o.hi - o.lo;
  }
  return -1;
}

fn main() -> int32 {
  var s: Span = { lo: 2, hi: 9 };
  println("{width(s)}");
  return 0;
}
```

```text
7
```

```mettle reject E0003
struct Span { lo: int32; hi: int32; }

type Ordered = Span where value.lo <= value.hi;

fn shift(o: Ordered, by: int32) -> int32 {
  o.lo = o.lo + by;
  return o.lo;
}

fn main() -> int32 {
  return 0;
}
```

## 10.5 Relations

`ref.relation.scope` A predicate may name a binding that is not in scope at
the declaration. The name is resolved at each conversion, and a conversion
where it does not resolve is ill-formed.

```mettle run
import "std/io";

type Index = int64 where value >= 0 && value < buf.length;

fn get(buf: int32[], i: int64) -> int32 {
  if (i >= 0 && i < buf.length) {
    var at: Index = (Index)i;
    return buf[(int64)at];
  }
  return 0;
}

fn main() -> int32 {
  var xs: int32[3] = [4, 5, 6];
  println("{get(xs, 2)} {get(xs, 9)}");
  return 0;
}
```

```text
6 0
```

## 10.6 Effect on checks

`ref.check.delete` Where a declared type proves that a fault cannot occur,
the implementation may omit the check for that fault. The observable
behaviour is unchanged (`conf.as-if`).

## 10.7 Deadlines

`ref.deadline.bound` `where cycles < N` on a function is ill-formed when the
longest path through the function costs `N` or more under the target's cost
model, and when the implementation finds no bound on some path. The cost
model is implementation-defined.

```mettle
fn tick(seed: int32) -> int32 where cycles < 400 {
  return seed * 3 + 1;
}

fn main() -> int32 {
  return tick(0) - 1;
}
```

```mettle reject D0001
fn tick(seed: int32) -> int32 where cycles < 20 {
  var total: int32 = seed;
  for i in 0..100 { total = total + i / (seed + 1); }
  return total;
}

fn main() -> int32 {
  return tick(1);
}
```

```mettle reject D0002
fn spin(n: int32) -> int32 where cycles < 400 {
  var i: int32 = 0;
  while (i != n) { i = i + 3; }
  return i;
}

fn main() -> int32 {
  return spin(3) - 3;
}
```

> `mettle target x86_64-windows` prints the model: `cost_op`, `cost_load`,
> `cost_multiply`, `cost_divide`, `cost_call` and the rest. The number bounds
> the IR as lowered and is not a prediction of hardware cycles.
