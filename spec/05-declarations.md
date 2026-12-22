# 5. Declarations

```ebnf
module = { declaration | ";" } end-of-module ;
declaration = import-declaration
            | { decorator } [ "export" ] item ;
item = function-declaration | kernel-declaration | variable-declaration
     | struct-declaration | enum-declaration | trait-declaration
     | impl-declaration | type-declaration | effect-declaration
     | extern-declaration | rewrite-declaration | theorem-declaration
     | comptime-for ;
decorator = "@" name [ "!" ] [ "(" [ decorator-argument { "," decorator-argument } ] ")" ] ;
decorator-argument = [ member-word ":" ] ( name | number | string-literal ) ;
```

Chapter 3 defines `import-declaration` and `export`. Traits and `impl` are in
chapter 8, `type` in chapter 10, `effect` in chapter 11, `rewrite`, `theorem`
and `comptime-for` in chapter 12, `extern` in chapter 13.

## 5.1 Module scope

`decl.scope.order` Module-scope declarations are visible throughout the
module, before and after the point of declaration. A function may call one
declared later, and a struct may name a type declared later.

```mettle run
import "std/io";

fn main() -> int32 {
  var p: Later = { n: later() };
  println("{p.n}");
  return 0;
}

fn later() -> int32 { return LIMIT; }

struct Later { n: int32; }

const LIMIT: int32 = 7;
```

```text
7
```

`decl.scope.unique` Two module-scope declarations of one name are
ill-formed, with two exceptions: a function may be declared without a body and
defined once (`decl.fn.forward`), and functions whose parameter types differ
overload one name (`decl.fn.overload`).

```mettle reject E0003
fn later() -> int32 { return 0; }
fn later() -> int32 { return 1; }

fn main() -> int32 {
  return later();
}
```

> Functions, variables, constants and types share one namespace per module.
> The diagnostic for a collision names the other declaration's place.

`decl.fn.overload` Functions with one name and different parameter types
form an overload set. A call takes the member whose parameters fit its
arguments best: per argument, an exact type ranks above a literal that fits,
which ranks above a widening conversion, and the chosen member ranks no lower
than any other in every argument and higher in one. A call that no member
fits, or that two fit equally, is ill-formed. A generic function may be a
member. A forward declaration whose signature no definition shares is not
one; it is ill-formed as `decl.fn.forward` says.

```mettle run
import "std/io";

struct Buffer { n: int32; }
struct Texture { n: int32; }
struct Handle<T> { index: uint32; }

fn destroy(h: Handle<Buffer>) -> string { return "buffer"; }
fn destroy(h: Handle<Texture>) -> string { return "texture"; }
fn size(x: int32) -> int32 { return 4; }
fn size(x: int64) -> int32 { return 8; }

fn main() -> int32 {
  var a: Handle<Buffer>;
  var b: Handle<Texture>;
  var wide: int64 = 2;
  println("{destroy(a)} {destroy(b)} {size(1)} {size(wide)}");
  return 0;
}
```

```text
buffer texture 4 8
```

```mettle reject E0003
fn pick(a: int64, b: int32) -> int32 { return 1; }
fn pick(a: int32, b: int64) -> int32 { return 2; }

fn main() -> int32 {
  var x: int32 = 1;
  return pick(x, x);
}
```

`decl.scope.statements` A statement at module scope is ill-formed. Only
declarations appear there.

```mettle reject E0003
fn main() -> int32 {
  return 0;
}

return 1;
```

## 5.2 Variables

```ebnf
variable-declaration = ( "var" | "const" ) declared-name [ ":" type ] [ "=" expression ] end ;
declared-name = composed-name | name ;
```

`decl.var.form` A variable declaration has a type, an initializer, or both.
With both, the initializer converts implicitly to the type.

```mettle reject E0002
fn main() -> int32 {
  var x;
  return 0;
}
```

`decl.var.zero` A variable declared without an initializer holds the zero
value of its type (`type.zero.value`). This applies to locals as well as
module-scope variables.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

var hits: int64;

fn main() -> int32 {
  var p: Point;
  var xs: int32[4];
  println("{hits} {p.x} {p.y} {xs[3]}");
  return 0;
}
```

```text
0 0 0 0
```

`decl.var.definite` Reading a scalar local before any assignment reaches it
is ill-formed, although its value would be zero. Taking its address counts as
an assignment for this rule.

```mettle reject E0003
fn main() -> int32 {
  var n: int32;
  return n;
}
```

```mettle run
import "std/io";

fn set(p: int32*) { *p = *p + 5; }

fn main() -> int32 {
  var n: int32;
  set(&n);
  println("{n}");
  return 0;
}
```

```text
5
```

> The rule is a lint with teeth: the storage is zeroed either way, and the
> diagnostic exists because a read of a never-assigned scalar is nearly
> always a mistake. Aggregates are exempt, since `var buf: uint8[256];` is the
> ordinary way to get a zeroed buffer.

`decl.var.inferred` A local declaration may omit its type when the
initializer states one. These initializers do: a literal; a cast; `new`; a
call to a function with a result; a lambda; a place expression or `&` of one;
a comparison or a logical operator; and an arithmetic expression whose
operands have one type after `expr.operand.literal`. An initializer whose
type comes from the usual arithmetic conversions of two different types does
not, and neither does an aggregate literal.

```mettle run
import "std/io";
import "std/mem";

struct Node { value: int32; }

fn load() -> int64 { return 9; }

fn main() -> int32 {
  var count = 0;
  var total = (int64)0;
  var node = new Node;
  var rows = load();
  var next = count + 1;
  var ok = rows > total;
  println("{count} {total} {node->value} {rows} {next} {ok}");
  free(node);
  return 0;
}
```

```text
0 0 0 9 1 true
```

```mettle reject E0003
fn main() -> int32 {
  var a: int32 = 2;
  var b: int64 = 3;
  var total = a * b;
  return (int32)total;
}
```

```mettle reject E0003
fn main() -> int32 {
  var r = { lo: 5, hi: 7 };
  return r.lo;
}
```

> [ideology.md](../docs/ideology.md) section 8 sets the line: a binding may
> omit its type "where the line already says it". A promoted type is one the
> reader has to compute, so it must be written. The diagnostic names the type
> to write.

`decl.var.global` A module-scope `var` writes its type. Its initializer is a
constant expression (`decl.const.expression`) or a call to a function defined
in the program, which the implementation evaluates during translation
(section 12.3).

```mettle reject E0003
var inferred = 5;

fn main() -> int32 {
  return inferred;
}
```

```mettle run
import "std/io";

fn seed() -> int32 { return 6 * 7; }

var answer: int32 = seed();

fn main() -> int32 {
  println("{answer}");
  return 0;
}
```

```text
42
```

## 5.3 Constants

`decl.const.form` `const` declares a name that cannot be assigned
(`stmt.assign.const`) and requires an initializer. A module-scope `const`
whose initializer is a numeric or string literal may omit its type.

```mettle run
import "std/io";

const MAX = 100;
const NAME: string = "mettle";
const HALF: float32 = 0.5;

fn main() -> int32 {
  const local = 4;
  println("{MAX} {NAME} {HALF} {local}");
  return 0;
}
```

```text
100 mettle 0.5 4
```

```mettle reject E0002
const EMPTY: int32;

fn main() -> int32 {
  return EMPTY;
}
```

`decl.const.expression` A constant expression is a literal, a module-scope
`const`, `sizeof`, or an operator applied to constant expressions. `if` and
`switch` used as values are constant expressions when their conditions and
the selected arm are. The initializer of a module-scope scalar `const` is a
constant expression.

```mettle run
import "std/io";

const WIDE: bool = true;
const SLOTS: int64 = if (WIDE) { 64 } else { 16 };
const BYTES: int64 = SLOTS * sizeof(int32) + 1;

var table: int32[SLOTS];

fn main() -> int32 {
  println("{BYTES} {table.length}");
  return 0;
}
```

```text
257 64
```

`decl.const.evaluated` The initializer of a module-scope `const` or `var`
that is not a constant expression is evaluated during translation, in
declaration order, and the program starts from the values those evaluations
leave. A scalar `const` evaluated this way is a constant expression
afterwards, so it may size an array. An initializer that writes a global
other than its own, or calls a function with no body in the program, is
ill-formed.

```mettle run
import "std/io";

fn nine() -> int32 { return 9; }

const A: int32 = nine();
const B: int64 = (int64)A * 2;

var cells: int32[B];

fn main() -> int32 {
  println("{A} {cells.length}");
  return 0;
}
```

```text
9 18
```

```mettle reject E0003
var count: int32 = 0;

fn next() -> int32 {
  count = count + 1;
  return count;
}

var first: int32 = next();

fn main() -> int32 {
  return first;
}
```

`decl.const.aggregate` A `const` of array or struct type holds an aggregate
literal, and any of its elements may be evaluated during translation.

```mettle run
import "std/io";

struct Range { lo: int32; hi: int32; }

const BOUNDS: Range[2] = [ { lo: 1, hi: 9 }, { lo: 2, hi: 8 } ];

fn squares() -> int32[4] {
  var t: int32[4];
  for i in 0..4 { t[i] = (int32)(i * i); }
  return t;
}

const SQUARES: int32[4] = squares();

fn main() -> int32 {
  println("{BOUNDS[1].hi} {SQUARES[3]}");
  return 0;
}
```

```text
8 9
```

## 5.4 Functions

```ebnf
function-declaration = "fn" declared-name [ type-parameters ] "(" [ parameters ] ")"
                       [ ( "->" | ":" ) results ] { function-clause } function-body ;
parameters = parameter { "," parameter } [ "," ".." ] ;
parameter = name ":" ( ".." | type ) ;
results = "(" type "," type { "," type } ")" | type ;
function-body = block [ ";" ]
              | "=" string-literal ( block | end )
              | "=" expression [ end ]
              | end ;
```

Chapter 8 defines `type-parameters`. `function-clause` covers `where` bounds
(8), deadlines (10.7), effect clauses (11), and `reference` and `explain`
(12).

`decl.fn.parameters` Parameters are local variables of the function body,
initialized from the arguments (`expr.call.by-value`). Two parameters of one
function do not share a name.

```mettle reject E0003
fn pick(a: int32, a: int32) -> int32 { return a; }

fn main() -> int32 {
  return pick(0, 1);
}
```

`decl.fn.result` `-> T` gives the function a result of type `T`. A function
without it returns nothing, and a call to it has no value. `: T` is accepted
in place of `-> T`.

```mettle run
import "std/io";

fn greet(name: string) { println("hello {name}"); }

fn twice(n: int32): int32 { return n * 2; }

fn main() -> int32 {
  greet("world");
  println("{twice(4)}");
  return 0;
}
```

```text
hello world
8
```

> The colon spelling parses (`parser_parse_function_declaration` accepts
> either token) and no document or stdlib module uses it. Prefer `->`.

`decl.fn.results` A parenthesized result list declares several results.
`return (a, b)` supplies them, and a tuple assignment (`stmt.assign.tuple`)
receives them. A function with a result list returns as many values as the
list has types.

```mettle reject E0003
fn bad() -> (int32, int32) {
  return 1;
}

fn main() -> int32 {
  return 0;
}
```

> Result lists are undocumented outside the test suite
> (`tests/test_multiple_returns.mettle`,
> `tests/err_multiple_returns_count.mettle`). A result list is not a tuple
> type: it cannot be stored in one variable or passed as one argument.

`decl.fn.forward` A function declaration that ends at `end` with no body is
a forward declaration. Its definition, in the same module, has the same
parameter and result types.

```mettle run
import "std/io";

fn helper(a: int32) -> int32;

fn main() -> int32 {
  println("{helper(41)}");
  return 0;
}

fn helper(a: int32) -> int32 { return a + 1; }
```

```text
42
```

```mettle reject E0003
fn helper(a: int32) -> int32;

fn helper(a: int64) -> int32 { return (int32)a; }

fn main() -> int32 {
  return helper(0);
}
```

> `decl.scope.order` makes forward declarations unnecessary inside one
> module. They remain for code translated from C.

`decl.fn.gather` A last parameter of type `T[..]` gathers the trailing
arguments of each call into a `T[]`. A call may pass zero of them. A single
argument that is already a `T[]` or a `T[N]` is passed through unwrapped.

```mettle run
import "std/io";

fn sum(xs: int32[..]) -> int32 {
  var total: int32 = 0;
  for x in xs { total = total + x; }
  return total;
}

fn forward(xs: int32[..]) -> int32 { return sum(xs); }

fn main() -> int32 {
  println("{sum(1, 2, 3)} {sum()} {forward(4, 5)}");
  return 0;
}
```

```text
6 0 9
```

```mettle reject E0003
fn bad(xs: int32[..], last: int32) -> int32 { return last; }

fn main() -> int32 {
  return bad(1, 2);
}
```

`decl.fn.main` A program that is linked into an executable defines a
function `main`. Execution starts there, and the value `main` returns is the
exit status. `main` takes no parameters, or `(argc: int32, argv: cstring*)`.

```mettle run exit=3
fn main() -> int32 {
  return 3;
}
```

```mettle run
import "std/io";

fn main(argc: int32, argv: cstring*) -> int32 {
  println("{argc}");
  return 0;
}
```

```text
1
```

> `mettle` 0.18.0 does not check the signature of `main`:
> `fn main(argc: int32) -> int64` compiles. A `main` with no result exits
> with status 0.

## 5.5 Structs

```ebnf
struct-declaration = "struct" declared-name [ type-parameters ] [ where-bounds ] "{" { struct-member } "}" ;
struct-member = "method" member-word "(" [ parameters ] ")" [ ( "->" | ":" ) type ] { effect-clause } block
              | name ":" type end
              | ";" ;
```

`decl.struct.fields` A struct declares its fields in order
(`type.struct.layout`). Fields are separated by `;` or line ends.

```mettle run
import "std/io";

struct Point {
  x: int32
  y: int32
}

fn main() -> int32 {
  var p: Point = { x: 3, y: 4 };
  println("{p.x + p.y}");
  return 0;
}
```

```text
7
```

`decl.struct.unique` Two fields of one struct do not share a name.

```mettle reject E0003
struct Pair { x: int32; x: int64; }

fn main() -> int32 {
  var p: Pair;
  p.x = 1;
  return (int32)p.x - 1;
}
```

`decl.struct.recursive` A struct does not contain itself by value, directly
or through other structs. It may contain a pointer to itself.

```mettle reject E0003
struct Node { value: int32; next: Node; }

fn main() -> int32 {
  var n: Node;
  return n.value;
}
```

`decl.struct.method` A method is a function whose first parameter is the
receiver. Its name is the struct name, `_`, and the method name, with the
suffix `__ptr` when the receiver is a pointer (`expr.call.method`). `method
m(...)` inside the struct body declares `T_m` with a first parameter
`this: T`, so the receiver is a copy, unless the body assigns to `this` or one
of its fields or takes `&this`. Then it declares `T_m__ptr` with a first
parameter `this: T*`, and a call on a variable, field or element passes its
address, so the write reaches the caller's value.

```mettle run
import "std/io";

struct Counter {
  n: int32;

  method bumped(by: int32) -> int32 {
    this.n = this.n + by;
    return this.n;
  }

  method read() -> int32 {
    return this.n;
  }
}

fn main() -> int32 {
  var c: Counter = { n: 1 };
  print("{c.bumped(2)} {c.n} {Counter_bumped__ptr(&c, 5)} ");
  println("{c.read()} {Counter_read(c)}");
  return 0;
}
```

```text
3 3 8 8 8
```

> `bumped` writes `this.n`, so it is `Counter_bumped__ptr` and changes `c`.
> `read` only reads, so it is `Counter_read` and takes a copy. A function that
> writes a field of a struct it took by value, where nothing reads the copy
> afterwards, draws warning `M0130`. `method drop()` is treated differently
> (`own.drop.method`).
>
> Method lookup is by name, which is why a method needs its own `export`
> (`mod.export.each`) and why `Counter_bumped` is callable as a plain
> function.

## 5.6 Enums

```ebnf
enum-declaration = "enum" declared-name [ "<" enum-parameter { "," enum-parameter } ">" ] [ ":" type ] "{" { variant [ "," ] } "}" ;
enum-parameter = name [ "=" type-argument ] ;
variant = declared-name [ "(" type { "," type } ")" ] [ "=" expression ] ;
```

`decl.enum.variants` The variants of an enum have distinct names. A plain
variant is named `E.V`. The constructor of a tagged variant is written
`V(e1, ..., en)` or `E.V(e1, ..., en)` with one argument per value the variant
carries, and a variant without a payload in a tagged enum is written `V` or
`E.V`.

```mettle run
import "std/io";

enum Color { Red = 1, Green = 2 }
enum Shape { Circle(float64), Rect(int32, int32), Empty }

fn main() -> int32 {
  var c: Color = Color.Green;
  var a: Shape = Circle(2.0);
  var b: Shape = Shape.Empty;
  var r: Shape = Shape.Rect(3, 4);
  match (a) { case Circle(r): { print("{r} "); } default: { } }
  match (b) { case Empty: { print("empty "); } default: { } }
  match (r) { case Rect(w, h): { print("{w * h} "); } default: { } }
  println("{(int32)c}");
  return 0;
}
```

```text
2.0 empty 12 2
```

```mettle reject E0003
enum Shape { Rect(int32, int32), Empty }

fn main() -> int32 {
  var s: Shape = Rect(3);
  return 0;
}
```

```mettle reject E0003
enum Twice { A, A }

fn main() -> int32 {
  return 0;
}
```

`decl.enum.bare` A variant also has its bare name, `V`, where no other
module-scope declaration takes that name. A struct, function or variable of
the same name takes it, and the variant is still `E.V`.

```mettle run
import "std/io";

enum Stage { Vertex, Fragment }
struct Vertex { x: float32; }

fn main() -> int32 {
  var v: Vertex = { x: 1.5 };
  var s: Stage = Stage.Vertex;
  println("{v.x} {(int32)s} {(int32)Fragment}");
  return 0;
}
```

```text
1.5 0 1
```

`decl.enum.ambiguous` Where two enums in scope have a variant of the same
name, an unqualified use of that name takes its enum from the type the context
expects. With no expected type it is ill-formed.

```mettle run
import "std/io";

enum Shape { Square(int32), Dot }
enum Tile { Square(int32), Blank }

fn main() -> int32 {
  var s: Shape = Square(4);
  var t: Tile = Tile.Square(5);
  match (s) { case Square(w): { print("{w} "); } case Dot: { } }
  match (t) { case Square(w): { println("{w}"); } case Blank: { } }
  return 0;
}
```

```text
4 5
```

```mettle reject E0003
enum Shape { Square(int32), Dot }
enum Tile { Square(int32), Blank }

fn main() -> int32 {
  var s = Square(4);
  match (s) { default: { } }
  return 0;
}
```

## 5.7 Decorators

`decl.decorator.known` A decorator names one of the decorators the
implementation defines. Those of `mettle` 0.18.0 are `@inline`, `@noinline`,
`@pure`, `@noalloc`, `@noreturn`, `@simd`, `@unroll`, `@parallel`, `@test`,
`@rule`, `@naked`, `@interrupt`, `@explicit`, `@swappable`, `@numerics`,
`@uniform`, `@conflict_free`, `@layout`, `@generate`, `@pass`, `@regalloc`,
`@insn`, `@alias` and `@device`. A program adds decorators by declaring
`@layout` and `@generate` functions
([metaprogramming.md](../docs/metaprogramming.md)). Any other name after `@`
is ill-formed. An argument may carry a label, and the decorator gives the
label its meaning ([isa.md](../docs/isa.md)).

```mettle accept
struct Machine {
  registers: uint32[4];
}

@insn("01 rd:2 0000 | imm:8", name: "li", asm: "{rd}, {imm}")
fn load_immediate(machine: Machine*, rd: uint32, imm: uint32) {
  machine->registers[rd] = imm;
}

fn main() -> int32 {
  return 0;
}
```

```mettle reject L0001
@fast fn work() -> int32 { return 1; }

fn main() -> int32 {
  return work();
}
```

`decl.decorator.meaning` A decorator does not change the observable
behaviour of a well-formed program. It adds a requirement the implementation
checks (`@pure`, `@noalloc`, `@simd`, `@inline!`, `@explicit`), states a fact
callers rely on (`@noreturn`), or directs how the implementation translates
the declaration.

```mettle reject F0004
var hits: int32 = 0;

@pure fn impure(x: int32) -> int32 {
  hits = hits + 1;
  return x;
}

fn main() -> int32 {
  return impure(0);
}
```

> `@parallel` is the exception to the first sentence in spirit: the loop it
> marks runs on several threads, and the programmer vouches that iterations
> do not write the same memory. A program where they do has a data race
> (`beh.undefined.race`). [declarations.md](../docs/declarations.md),
> "Decorators", gives each decorator's contract.
