# 8. Generics and traits

```ebnf
type-parameters = "<" type-parameter { "," type-parameter } ">" ;
type-parameter = name [ ":" bounds ] [ "=" type-argument ] ;
bounds = trait-reference { "+" trait-reference } ;
trait-reference = type-name [ type-arguments ] ;
where-bounds = "where" name ":" bounds { "," name ":" bounds } ;
trait-declaration = "trait" name [ type-parameters ] ( "{" { function-declaration } "}" | end ) ;
impl-declaration = "impl" [ type-parameters ] trait-reference "for" type ( "{" { function-declaration } "}" | end ) ;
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

`gen.param.constant` A type argument may be an integer constant: a literal,
a `const` with a folded integer value, or a variant of a plain enum. The
parameter it binds is a constant parameter. It may size an array and stands
for its value in expressions. Two argument lists that fold to the same values
name one instance. A type given for a parameter that sizes an array, or a
constant given for one that is used as a type, is ill-formed.

```mettle run
import "std/io";

const CAP = 2 * 4;

struct Fixed<T, N> { items: T[N]; count: int32; }

fn capacity<T, N>(f: Fixed<T, N>*) -> int64 { return N; }

fn sum<N>(xs: int32[N]) -> int32 {
  var total: int32 = 0;
  for i: int64 in 0..N { total = total + xs[i]; }
  return total;
}

fn main() -> int32 {
  var f: Fixed<int32, CAP>;
  var g: Fixed<int32, 8> = f;
  var xs: int32[3] = [4, 5, 6];
  println("{capacity(&g)} {g.items.length} {sum(xs)}");
  return 0;
}
```

```text
8 8 15
```

```mettle reject E0003
struct Fixed<T, N> { items: T[N]; }

fn main() -> int32 {
  var f: Fixed<int32, float32>;
  return 0;
}
```

`gen.param.default` A type parameter may name a default, written after `=`.
Every later parameter then names one too. An argument list that stops early
takes the defaults for the rest, and a default may name an earlier parameter.

```mettle run
import "std/io";

struct Pool<T, A = int32, B = A> { v: T; a: A; b: B; }

fn main() -> int32 {
  var p: Pool<int8>;
  var q: Pool<int8, int32, int32> = p;
  println("{sizeof(Pool<int8>)} {sizeof(Pool<int8, int64>)} {q.a}");
  return 0;
}
```

```text
12 24 0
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

`gen.infer.expected` A type parameter that no non-literal argument
determines takes its type from the type the call's result is expected to
have: the declared type of a variable it initializes, the return type of the
function it is returned from, the type of the place it is assigned to, or a
parameter type of a non-generic function it is passed to. A literal argument
that does not fit that type leaves the parameter to the literal.

```mettle run
import "std/io";

struct Pair<T> { a: T; b: T; }

fn make<T>(a: T, b: T) -> Pair<T> { return { a: a, b: b }; }
fn wide() -> Pair<int64> { return make(1, 2); }

fn main() -> int32 {
  var q: Pair<float32> = make(1.0, 2.0);
  var r: Pair<int64> = make(3, 4);
  println("{sizeof(Pair<float32>)} {q.b} {r.a} {wide().b}");
  return 0;
}
```

```text
8 2.0 3 2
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

`gen.trait.instance` An `impl` may name one instance of a generic type, and
two instances may implement one trait separately. An `impl` with type
parameters, `impl<T> Tr for G<T>`, applies to every instance its type
matches, under the bounds it states.

```mettle run
import "std/io";

struct Buffer { n: int32; }
struct Texture { n: int32; }
struct Handle<T> { index: uint32; }
struct Cell<T> { v: T; }

trait Describe { fn describe(self: Self) -> string; }

impl Describe for Handle<Buffer> {
  fn describe(self: Handle<Buffer>) -> string { return "buffer handle"; }
}
impl Describe for Handle<Texture> {
  fn describe(self: Handle<Texture>) -> string { return "texture handle"; }
}
impl Describe for int32 {
  fn describe(self: int32) -> string { return "int32"; }
}
impl<T: Describe> Describe for Cell<T> {
  fn describe(self: Cell<T>) -> string { return "cell of {self.v.describe()}"; }
}

fn show<T: Describe>(x: T) -> string { return x.describe(); }

fn main() -> int32 {
  var a: Handle<Buffer>;
  var b: Handle<Texture>;
  var c: Cell<int32> = { v: 1 };
  println("{show(a)}, {show(b)}, {show(c)}");
  return 0;
}
```

```text
buffer handle, texture handle, cell of int32
```

`gen.trait.param` A trait may take type parameters. A bound or an `impl`
names the trait with arguments. Where a type implements one trait for several
argument lists, a method call takes the `impl` whose parameter types fit the
arguments.

```mettle run
import "std/io";

struct Buffer { n: int32; }

trait Store<T> { fn put(self: Self*, v: T); }

impl Store<int32> for Buffer {
  fn put(self: Buffer*, v: int32) { self->n = v; }
}
impl Store<float64> for Buffer {
  fn put(self: Buffer*, v: float64) { self->n = (int32)(v * 10.0); }
}

fn fill<S: Store<int32>>(s: S*) { s->put(12); }

fn main() -> int32 {
  var b: Buffer;
  fill(&b);
  print("{b.n} ");
  b.put(2.5);
  println("{b.n}");
  return 0;
}
```

```text
12 25
```

`gen.trait.static` A trait function without a receiver is called on a type,
`T.f()`, where `T` is a type that implements the trait or a type parameter
bound by it.

```mettle run
import "std/io";

struct Buffer { n: int32; }

trait Resource { fn kind() -> string; }
impl Resource for Buffer { fn kind() -> string { return "buffer"; } }

fn name<T: Resource>() -> string { return T.kind(); }

fn main() -> int32 {
  println("{name<Buffer>()} {Buffer.kind()}");
  return 0;
}
```

```text
buffer buffer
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
