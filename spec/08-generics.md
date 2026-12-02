# 8. Generics and traits

```ebnf
type-parameters = "<" type-parameter { "," type-parameter } ">" ;
type-parameter = name [ ":" bounds ] ;
bounds = type-name { "+" type-name } ;
where-bounds = "where" name ":" bounds { "," name ":" bounds } ;
trait-declaration = "trait" name ( "{" { function-declaration } "}" | end ) ;
impl-declaration = "impl" type-name "for" type ( "{" { function-declaration } "}" | end ) ;
```

## 8.1 Type parameters

`gen.param.instance` A function, struct or enum with type parameters is
instantiated once for each distinct list of type arguments. Static rules
apply to each instance, after substitution. A body that is never instantiated
is parsed and not type checked.

```mettle run
import "std/io";

struct Pair<T, U> { first: T; second: U; }

fn swap<T, U>(p: Pair<T, U>) -> Pair<U, T> {
  var r: Pair<U, T> = { first: p.second, second: p.first };
  return r;
}

fn main() -> int32 {
  var p: Pair<int32, string> = { first: 7, second: "seven" };
  var q: Pair<string, int32> = swap<int32, string>(p);
  println("{q.first} {q.second}");
  return 0;
}
```

```text
seven 7
```

```mettle reject E0003
fn broken<T>(x: T) -> T { return x.missing; }

fn main() -> int32 {
  return broken<int32>(1);
}
```

```mettle
fn broken<T>(x: T) -> T { return x.missing; }

fn main() -> int32 {
  return 0;
}
```

> `mettle` monomorphizes before it type checks
> (`src/semantic/monomorphize.c`), so an error in a generic body is reported
> per instance.

`gen.param.enum` An enum may have type parameters. A constructor takes its
type arguments from the type the context expects.

```mettle run
import "std/io";

enum Maybe<T> { Yes(T), No }

fn half(n: int32) -> Maybe<int32> {
  if (n % 2 != 0) { return No; }
  return Yes(n / 2);
}

fn main() -> int32 {
  match (half(8)) {
    case Yes(v): { println("{v}"); }
    case No: { println("odd"); }
  }
  return 0;
}
```

```text
4
```

```mettle reject E0003
enum Maybe<T> { Yes(T), No }

fn main() -> int32 {
  var m = Yes(3);
  match (m) { default: { } }
  return 0;
}
```

## 8.2 Inference

`gen.infer.argument` A call that omits its type arguments infers each one by
matching parameter types against argument types, through pointers, arrays and
generic types. A literal argument contributes `int32` or `float64`.

```mettle run
import "std/io";

fn first<T>(xs: T*, n: int32) -> T { return xs[n]; }

fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var xs: int64[3] = [10, 20, 30];
  println("{first(&xs[0], 1)} {size_of(7)} {size_of(2.5)}");
  return 0;
}
```

```text
20 4 8
```

`gen.infer.conflict` A call is ill-formed when two arguments give one type
parameter different types, or when no argument determines a type parameter.

```mettle reject E0003
fn pair<T>(a: T, b: T) -> T { return a; }

fn main() -> int32 {
  return pair(1, "x");
}
```

```mettle reject E0003
fn make<T>(n: int32) -> int64 { return sizeof(T) * n; }

fn main() -> int32 {
  return (int32)make(3);
}
```

`gen.infer.angle` After a name, `<` begins a type argument list if one parses
and a `(` follows its `>`. Otherwise it is the less-than operator.

```mettle run
import "std/io";

fn id<T>(x: T) -> T { return x; }

fn main() -> int32 {
  var a: int32 = 1;
  var b: int32 = 2;
  println("{a < b} {id<int32>(3)}");
  return 0;
}
```

```text
true 3
```

> `tests/generic_call_lt_ambiguity.mettle` holds the shapes that once
> misparsed, such as `v < bounds[i].lo`.

## 8.3 Generic methods

`gen.method.receiver` A method of a generic struct is a generic function
whose receiver is the struct at its type parameters. A method call takes its
type arguments from the receiver.

```mettle run
import "std/io";

struct Box<T> { value: T; }

fn Box_get<T>(b: Box<T>) -> T { return b.value; }
fn Box_set__ptr<T>(b: Box<T>*, v: T) { b->value = v; }

fn main() -> int32 {
  var b: Box<int64> = { value: 7 };
  b.set(9);
  println("{b.get()}");
  return 0;
}
```

```text
9
```

## 8.4 Traits

`gen.trait.bound` A bound `T: A + B` restricts `T` to types that implement
`A` and `B`. A call whose type argument lacks an implementation is ill-formed.
Bounds may also follow the result type in a `where` clause.

```mettle run
import "std/io";

trait Addable;
impl Addable for int32;

fn add_one<T: Addable>(v: T) -> T { return v + 1; }
fn add_two<T>(v: T) -> T where T: Addable { return v + 2; }

fn main() -> int32 {
  println("{add_one(41)} {add_two(40)}");
  return 0;
}
```

```text
42 42
```

```mettle reject E0003
trait Addable;
impl Addable for int32;

fn add_one<T: Addable>(v: T) -> T { return v + 1; }

fn main() -> int32 {
  return (int32)add_one<float64>(1.0);
}
```

> A bound admits a type. It does not restrict the body: `add_one` may use
> any operator its instances support, because the body is checked after
> substitution.

`gen.trait.method` A trait may declare function signatures over `Self`. An
`impl` defines each of them, with bodies. In a function with the bound, a
method call on a value of type `T` calls the `impl` for the type argument.

```mettle run
import "std/io";

trait Shape {
  fn area(self: Self) -> int32;
}

struct Square { w: int32; }
struct Rect { w: int32; h: int32; }

impl Shape for Square {
  fn area(self: Square) -> int32 { return self.w * self.w; }
}

impl Shape for Rect {
  fn area(self: Rect) -> int32 { return self.w * self.h; }
}

fn twice<T: Shape>(s: T) -> int32 { return s.area() * 2; }

fn main() -> int32 {
  var s: Square = { w: 3 };
  var r: Rect = { w: 2, h: 5 };
  println("{twice(s)} {twice(r)}");
  return 0;
}
```

```text
18 20
```

```mettle reject E0003
trait Shape {
  fn area(self: Self) -> int32;
}

struct Square { w: int32; }

impl Shape for Square;

fn twice<T: Shape>(s: T) -> int32 { return s.area() * 2; }

fn main() -> int32 {
  var s: Square = { w: 3 };
  return twice(s);
}
```

> Dispatch is static. Trait objects do not exist in the language;
> `std/meta` generates one with `@dyn`
> ([metaprogramming.md](../docs/metaprogramming.md)).
